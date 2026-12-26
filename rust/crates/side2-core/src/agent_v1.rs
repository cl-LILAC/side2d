//! `agent.v1` session directory, launch profile policy, and durable request ledger.
//! Exact port of `daemon/agent_directory.{hpp,cpp}` and `daemon/agent_store.{hpp,cpp}`.

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::ffi::CString;
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::path::Path;

use serde_json::{json, Value};
use side2_proto::{
    AgentState, AgentStatusUpdate, Message, PaneKind, Problem, TerminalLifecycleKind,
    WorkspaceState,
};

use crate::config_store::sha256_hex;
use crate::fs_util::private_directory;
use crate::ops::{allows_session, allows_space, has_scopes, CallerContext, Scope};

#[derive(Debug, Clone)]
pub struct AgentActor {
    pub grants: CallerContext,
    pub subject: String,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct AgentLocation {
    pub space: u64,
    pub tab: u64,
    pub name: String,
    pub ambiguous: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AgentSession {
    pub id: u64,
    pub location: AgentLocation,
    pub session_ref: String,
    pub harness: String,
    pub external: String,
    pub owner: String,
    pub state: AgentState,
    pub alive: bool,
    pub prompt: bool,
    pub question_pending: bool,
    pub ready: bool,
    pub exit_status: Option<i32>,
    pub round: String,
    pub reported_round: String,
    pub outcome: String,
    pub active: bool,
}

impl Default for AgentSession {
    fn default() -> Self {
        Self {
            id: 0,
            location: AgentLocation::default(),
            session_ref: String::new(),
            harness: String::new(),
            external: String::new(),
            owner: String::new(),
            state: AgentState::Unknown,
            alive: true,
            prompt: false,
            question_pending: false,
            ready: false,
            exit_status: None,
            round: String::new(),
            reported_round: String::new(),
            outcome: String::new(),
            active: false,
        }
    }
}

impl AgentSession {
    pub fn visible(&self, actor: &AgentActor) -> bool {
        let sp = if self.location.space != 0 {
            Some(self.location.space)
        } else {
            None
        };
        allows_session(&actor.grants, self.id, sp)
    }

    pub fn may_message(&self, actor: &AgentActor) -> bool {
        if !self.visible(actor) || self.location.ambiguous || self.location.tab == 0 {
            return false;
        }
        let g = &actor.grants;
        if !self.owner.is_empty()
            && actor.subject == self.owner
            && has_scopes(g, Scope::AGENT_OWNED)
        {
            return true;
        }
        has_scopes(g, Scope::AGENT_GRANTED) && !g.allowed_session_ids.is_empty()
    }

    pub fn can_message(&self, actor: &AgentActor) -> bool {
        self.may_message(actor)
            && self.alive
            && !self.prompt
            && !self.question_pending
            && !self.active
            && self.ready
            && self.state == AgentState::Idle
            && !self.harness.is_empty()
    }

    pub fn metadata_json(&self, actor: &AgentActor) -> Value {
        let id_or_null = |v: u64| {
            if v != 0 {
                json!(v.to_string())
            } else {
                Value::Null
            }
        };
        let opt_text = |s: &str| {
            if s.is_empty() {
                Value::Null
            } else {
                json!(s)
            }
        };
        let state_str = match self.state {
            AgentState::Unknown => "unknown",
            AgentState::Working => "working",
            AgentState::Idle => "idle",
            AgentState::Blocked => "blocked",
            AgentState::Exited => "exited",
        };
        json!({
            "space_id": id_or_null(self.location.space),
            "tab_id": id_or_null(self.location.tab),
            "session_id": self.id.to_string(),
            "session_ref": self.session_ref,
            "name": self.location.name,
            "alive": self.alive,
            "exit_status": self.exit_status,
            "harness": opt_text(&self.harness),
            "state": state_str,
            "question_pending": self.question_pending,
            "needs_input": self.prompt || self.question_pending || self.state == AgentState::Blocked,
            "round_id": opt_text(&self.round),
            "round_state": if self.round.is_empty() { Value::Null } else if self.active { json!("active") } else { json!("ended") },
            "round_source": if self.round.is_empty() { Value::Null } else if self.reported_round.is_empty() { json!("observed") } else { json!("reported") },
            "outcome": opt_text(&self.outcome),
            "owned": !self.owner.is_empty() && self.owner == actor.subject,
            "can_message": self.can_message(actor),
        })
    }
}

fn clean_label(s: &str) -> String {
    if s.len() > 256 {
        return String::new();
    }
    s.chars()
        .map(|c| {
            if (c as u32) < 32 || (c as u32) == 127 {
                ' '
            } else {
                c
            }
        })
        .collect()
}

fn question_pending(a: &AgentStatusUpdate) -> bool {
    a.source.ends_with("+question") || a.source == "screen:question"
}

#[derive(Clone)]
struct DirEvent {
    cursor: u64,
    kind: String,
    session: AgentSession,
}

#[derive(Clone, PartialEq, Eq)]
struct DirSpace {
    name: String,
    active_tab: u64,
}

#[derive(Clone, PartialEq, Eq)]
struct DirTab {
    title: String,
    space: u64,
    active_session: u64,
}

pub struct AgentDirectory {
    epoch: u64,
    cursor: u64,
    next_ref: u64,
    next_round: u64,
    active_space: u64,
    spaces: BTreeMap<u64, DirSpace>,
    tabs: BTreeMap<u64, DirTab>,
    locations: BTreeMap<u64, AgentLocation>,
    sessions: BTreeMap<u64, AgentSession>,
    prompts: BTreeMap<(u64, u64), u64>,
    history: VecDeque<DirEvent>,
}

impl AgentDirectory {
    pub const CAPACITY: usize = 1024;

    pub fn new(epoch: u64) -> Self {
        Self {
            epoch,
            cursor: 0,
            next_ref: 0,
            next_round: 0,
            active_space: 0,
            spaces: BTreeMap::new(),
            tabs: BTreeMap::new(),
            locations: BTreeMap::new(),
            sessions: BTreeMap::new(),
            prompts: BTreeMap::new(),
            history: VecDeque::new(),
        }
    }

    pub fn generation(&self) -> u64 {
        self.epoch
    }

    fn publish(&mut self, kind: &str, session: AgentSession) {
        self.cursor += 1;
        self.history.push_back(DirEvent {
            cursor: self.cursor,
            kind: kind.to_string(),
            session,
        });
        while self.history.len() > Self::CAPACITY {
            self.history.pop_front();
        }
    }

    fn ensure(&mut self, id: u64) -> &mut AgentSession {
        if !self.sessions.contains_key(&id) {
            self.next_ref += 1;
            let mut s = AgentSession {
                id,
                session_ref: format!("{}.{}", self.epoch, self.next_ref),
                ..Default::default()
            };
            if let Some(loc) = self.locations.get(&id) {
                s.location = loc.clone();
            }
            let snap = s.clone();
            self.sessions.insert(id, s);
            self.publish("created", snap);
        }
        self.sessions.get_mut(&id).unwrap()
    }

    fn begin_round(&mut self, id: u64) {
        self.next_round += 1;
        let r = self.next_round.to_string();
        if let Some(s) = self.sessions.get_mut(&id) {
            s.round = r;
            s.active = true;
            s.outcome.clear();
            s.reported_round.clear();
        }
    }

    fn replace_session(&mut self, id: u64) {
        let Some(old) = self.sessions.get(&id).cloned() else {
            return;
        };
        self.publish("replaced", old.clone());
        self.next_ref += 1;
        let waiting = self.prompts.values().any(|&sid| sid == id);
        let fresh = AgentSession {
            id,
            session_ref: format!("{}.{}", self.epoch, self.next_ref),
            location: old.location,
            prompt: waiting,
            ..Default::default()
        };
        self.sessions.insert(id, fresh);
    }

    fn mark_exited(&mut self, id: u64, status: i32) {
        let already = self
            .sessions
            .get(&id)
            .is_some_and(|s| !s.alive && (s.exit_status.is_some() || status < 0));
        if already {
            return;
        }
        let s = self.ensure(id);
        s.state = AgentState::Exited;
        s.alive = false;
        s.active = false;
        s.ready = false;
        s.prompt = false;
        s.question_pending = false;
        if status >= 0 {
            s.exit_status = Some(status);
        }
        let snap = s.clone();
        self.publish("exited", snap);
    }

    fn sync_prompt(&mut self, id: u64) {
        if id == 0 {
            return;
        }
        let waiting = self.prompts.values().any(|&sid| sid == id);
        let s = self.ensure(id);
        let w = s.alive && waiting;
        if s.prompt != w {
            s.prompt = w;
            let snap = s.clone();
            self.publish("updated", snap);
        }
    }

    pub fn workspace(&mut self, ws: &WorkspaceState) {
        let mut next_spaces = BTreeMap::new();
        let mut next_tabs = BTreeMap::new();
        let mut next_locations: BTreeMap<u64, AgentLocation> = BTreeMap::new();
        for sp in &ws.spaces {
            next_spaces.insert(
                sp.space_id.0,
                DirSpace {
                    name: clean_label(&sp.name),
                    active_tab: sp.active_tab_id.0,
                },
            );
        }
        for tab in &ws.tabs {
            let mut active_session = 0u64;
            for (i, n) in tab.nodes.iter().enumerate() {
                if n.is_split || n.kind != PaneKind::Terminal || n.session_id.0 == 0 {
                    continue;
                }
                if next_locations.contains_key(&n.session_id.0) {
                    next_locations.insert(
                        n.session_id.0,
                        AgentLocation {
                            space: 0,
                            tab: 0,
                            name: String::new(),
                            ambiguous: true,
                        },
                    );
                } else {
                    next_locations.insert(
                        n.session_id.0,
                        AgentLocation {
                            space: tab.space_id.0,
                            tab: tab.tab_id.0,
                            name: clean_label(&n.pane_name),
                            ambiguous: false,
                        },
                    );
                }
                if i == tab.active_leaf as usize {
                    active_session = n.session_id.0;
                }
            }
            next_tabs.insert(
                tab.tab_id.0,
                DirTab {
                    title: clean_label(&tab.title),
                    space: tab.space_id.0,
                    active_session,
                },
            );
        }
        if self.spaces == next_spaces
            && self.tabs == next_tabs
            && self.locations == next_locations
            && self.active_space == ws.active_space_id.0
        {
            return;
        }
        self.active_space = ws.active_space_id.0;
        self.spaces = next_spaces;
        self.tabs = next_tabs;
        self.locations = next_locations;
        self.publish("workspace", AgentSession::default());

        let sids: Vec<u64> = self.sessions.keys().copied().collect();
        for id in sids {
            let new_loc = self.locations.get(&id).cloned().unwrap_or_default();
            let old_loc = self.sessions.get(&id).unwrap().location.clone();
            if new_loc == old_loc {
                continue;
            }
            if old_loc.tab != 0 && (old_loc.tab != new_loc.tab || old_loc.space != new_loc.space) {
                let snap = self.sessions.get(&id).unwrap().clone();
                self.publish("detached", snap);
            }
            if let Some(s) = self.sessions.get_mut(&id) {
                s.location = new_loc;
            }
            let snap = self.sessions.get(&id).unwrap().clone();
            self.publish("updated", snap);
        }
    }

    pub fn event(&mut self, msg: &Message) {
        match msg {
            Message::WorkspaceStateUpdated(w) => self.workspace(&w.state),
            Message::TerminalLifecycleEvent(e) => {
                let id = e.session_id.0;
                match e.kind {
                    TerminalLifecycleKind::Created => {
                        let _ = self.ensure(id);
                    }
                    TerminalLifecycleKind::Exited => self.mark_exited(id, e.exit_status),
                    TerminalLifecycleKind::Removed => {
                        if let Some(removed) = self.sessions.remove(&id) {
                            self.publish("removed", removed);
                        }
                        self.prompts.retain(|_, sid| *sid != id);
                    }
                    TerminalLifecycleKind::Detached => {}
                }
            }
            Message::TerminalStatusUpdate(t) => {
                if t.alive {
                    let _ = self.ensure(t.session_id.0);
                } else {
                    self.mark_exited(t.session_id.0, t.exit_status);
                }
            }
            Message::PromptOpened(p) => {
                self.prompts
                    .insert((p.prompt_id, p.prompt_epoch), p.session_id.0);
                self.sync_prompt(p.session_id.0);
            }
            Message::PromptV2Opened(p) => {
                self.prompts
                    .insert((p.prompt_id, p.prompt_epoch), p.session_id.0);
                self.sync_prompt(p.session_id.0);
            }
            Message::PromptResult(r) => {
                if let Some(sid) = self.prompts.remove(&(r.prompt_id, r.prompt_epoch)) {
                    self.sync_prompt(sid);
                }
            }
            Message::PromptV2Result(r) => {
                if let Some(sid) = self.prompts.remove(&(r.prompt_id, r.prompt_epoch)) {
                    self.sync_prompt(sid);
                }
            }
            _ => {}
        }
    }

    pub fn status(
        &mut self,
        a: &AgentStatusUpdate,
        ready: bool,
        round_id: &str,
        outcome: &str,
    ) {
        let id = a.session_id.0;
        let _ = self.ensure(id);
        if !self.sessions.get(&id).is_some_and(|s| s.alive) {
            return;
        }
        let before = self.sessions.get(&id).unwrap().clone();
        let harness = clean_label(&a.harness);
        let needs_replace = {
            let s = self.sessions.get(&id).unwrap();
            (s.harness == "nanocoder" && harness.is_empty() && a.state == AgentState::Unknown)
                || (!s.harness.is_empty() && !harness.is_empty() && s.harness != harness)
                || (!s.external.is_empty()
                    && !a.external_session_id.is_empty()
                    && s.external != a.external_session_id)
        };
        if needs_replace {
            self.replace_session(id);
        }
        let need_begin_working = {
            let s = self.sessions.get_mut(&id).unwrap();
            if !harness.is_empty() {
                s.harness = harness;
            }
            if !a.external_session_id.is_empty() {
                s.external = a.external_session_id.clone();
            }
            s.ready = ready;
            s.question_pending = question_pending(a);
            s.state = a.state;
            a.state == AgentState::Working && !s.active
        };
        if need_begin_working {
            self.begin_round(id);
        }
        if a.state == AgentState::Idle || a.state == AgentState::Exited {
            if let Some(s) = self.sessions.get_mut(&id) {
                s.active = false;
            }
        }
        if !round_id.is_empty() && round_id.len() <= 128 {
            let matches_id = self
                .sessions
                .get(&id)
                .is_some_and(|s| a.harness == s.harness && a.external_session_id == s.external);
            if matches_id {
                let (cur_rep, cur_round) = {
                    let s = self.sessions.get(&id).unwrap();
                    (s.reported_round.clone(), s.round.clone())
                };
                if cur_rep != round_id {
                    if !cur_rep.is_empty() && a.state == AgentState::Working {
                        self.begin_round(id);
                    }
                    if cur_round.is_empty() {
                        self.begin_round(id);
                        if let Some(s) = self.sessions.get_mut(&id) {
                            s.active =
                                a.state != AgentState::Idle && a.state != AgentState::Exited;
                        }
                    }
                    if let Some(s) = self.sessions.get_mut(&id) {
                        if s.reported_round.is_empty() {
                            s.reported_round = round_id.to_string();
                        }
                    }
                }
                if let Some(s) = self.sessions.get_mut(&id) {
                    if s.reported_round == round_id
                        && !s.active
                        && s.outcome.is_empty()
                        && matches!(outcome, "completed" | "failed" | "cancelled")
                    {
                        s.outcome = outcome.to_string();
                    }
                }
            }
        }
        let after = self.sessions.get(&id).unwrap().clone();
        if after != before {
            self.publish("updated", after);
        }
    }

    pub fn owned(&mut self, id: u64, subject: &str, harness: &str) {
        let s = self.ensure(id);
        if !s.harness.is_empty() && s.harness != harness {
            return;
        }
        s.owner = subject.to_string();
        s.harness = harness.to_string();
        let snap = s.clone();
        self.publish("updated", snap);
    }

    pub fn find(&self, id: u64) -> Option<&AgentSession> {
        self.sessions.get(&id)
    }

    pub fn target(&self, space: u64, tab: u64) -> bool {
        self.spaces.contains_key(&space)
            && self.tabs.get(&tab).is_some_and(|t| t.space == space)
    }

    pub fn snapshot(&self, actor: &AgentActor) -> Value {
        let restricted = !actor.grants.allowed_session_ids.is_empty();
        let mut sessions_arr = Vec::new();
        let mut tabs_arr = Vec::new();
        let mut spaces_arr = Vec::new();
        let mut vis_sessions = BTreeSet::new();
        let mut vis_tabs = BTreeSet::new();
        let mut vis_spaces = BTreeSet::new();

        for (&id, s) in &self.sessions {
            if !s.visible(actor) {
                continue;
            }
            sessions_arr.push(s.metadata_json(actor));
            vis_sessions.insert(id);
            vis_tabs.insert(s.location.tab);
            vis_spaces.insert(s.location.space);
        }
        for (&id, t) in &self.tabs {
            if !allows_space(&actor.grants, t.space) || (restricted && !vis_tabs.contains(&id)) {
                continue;
            }
            vis_tabs.insert(id);
            let active_sid = if vis_sessions.contains(&t.active_session) && t.active_session != 0 {
                json!(t.active_session.to_string())
            } else {
                Value::Null
            };
            tabs_arr.push(json!({
                "space_id": t.space.to_string(),
                "tab_id": id.to_string(),
                "title": t.title,
                "active_session_id": active_sid,
            }));
        }
        let mut active_space_id = Value::Null;
        for (&id, sp) in &self.spaces {
            if !allows_space(&actor.grants, id) || (restricted && !vis_spaces.contains(&id)) {
                continue;
            }
            let active_tid = if vis_tabs.contains(&sp.active_tab) && sp.active_tab != 0 {
                json!(sp.active_tab.to_string())
            } else {
                Value::Null
            };
            spaces_arr.push(json!({
                "space_id": id.to_string(),
                "name": sp.name,
                "active_tab_id": active_tid,
            }));
            if id == self.active_space {
                active_space_id = json!(id.to_string());
            }
        }

        json!({
            "epoch": self.epoch.to_string(),
            "cursor": self.cursor.to_string(),
            "sessions": sessions_arr,
            "tabs": tabs_arr,
            "spaces": spaces_arr,
            "active_space_id": active_space_id,
        })
    }

    pub fn watch(&self, actor: &AgentActor, expected_epoch: u64, after: u64) -> Value {
        let oldest = self.history.front().map(|e| e.cursor).unwrap_or(0);
        let reset = expected_epoch != self.epoch
            || after > self.cursor
            || (oldest > 0 && after < oldest - 1);
        if reset {
            return json!({
                "epoch": self.epoch.to_string(),
                "cursor": self.cursor.to_string(),
                "reset": true,
                "events": [],
                "more": false,
            });
        }
        let mut events = Vec::new();
        let mut last_cursor = self.cursor;
        let mut more = false;
        for e in &self.history {
            if e.cursor <= after || (e.session.id != 0 && !e.session.visible(actor)) {
                continue;
            }
            let mut item = json!({
                "kind": e.kind,
                "cursor": e.cursor.to_string(),
            });
            if e.session.id != 0 {
                item["session"] = e.session.metadata_json(actor);
            }
            events.push(item);
            if events.len() >= 128 {
                last_cursor = e.cursor;
                more = e.cursor < self.cursor;
                break;
            }
        }
        json!({
            "epoch": self.epoch.to_string(),
            "cursor": last_cursor.to_string(),
            "reset": false,
            "events": events,
            "more": more,
        })
    }
}

// ---------- Profiles & Durable Request Ledger ----------

#[derive(Debug, Clone)]
pub struct AgentProfile {
    pub id: String,
    pub label: String,
    pub harness: String,
    pub executable: String,
    pub cwd: String,
    pub spaces: BTreeSet<u64>,
}

impl AgentProfile {
    /// Check the installed program on each launch. A profile may survive a
    /// package upgrade, permission change, or a new symlink target.
    pub fn checked_program(&self) -> Option<String> {
        use std::io::Read;
        use std::os::unix::fs::{MetadataExt, OpenOptionsExt};

        let executable = fs::canonicalize(&self.executable).ok()?;
        if !crate::native_agent_path(&executable, &self.harness) {
            return None;
        }
        let mut file = fs::OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW | libc::O_NONBLOCK)
            .open(&executable)
            .ok()?;
        let info = file.metadata().ok()?;
        if !info.is_file()
            || (info.uid() != 0 && info.uid() != unsafe { libc::geteuid() })
            || info.mode() & 0o6022 != 0
        {
            return None;
        }
        let mut magic = [0; 4];
        file.read_exact(&mut magic).ok()?;
        if &magic != b"\x7fELF" || !Path::new(&self.cwd).is_dir() {
            return None;
        }
        let program = executable.to_str()?;
        for path in [program, self.cwd.as_str()] {
            let path = CString::new(path).ok()?;
            if unsafe { libc::access(path.as_ptr(), libc::X_OK) } != 0 {
                return None;
            }
        }
        Some(program.to_string())
    }
}

fn read_private_json(parent: RawFd, name: &str, limit: usize) -> Result<Option<Value>, Problem> {
    let cname = CString::new(name).map_err(|_| Problem::invalid("invalid agent file name"))?;
    let raw = unsafe {
        libc::openat(
            parent,
            cname.as_ptr(),
            libc::O_RDONLY | libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK,
        )
    };
    if raw < 0 {
        if io::Error::last_os_error().raw_os_error() == Some(libc::ENOENT) {
            return Ok(None);
        }
        return Err(Problem::invalid("invalid agent policy or receipt"));
    }
    let file = unsafe { OwnedFd::from_raw_fd(raw) };
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::fstat(file.as_raw_fd(), &mut st) } != 0
        || (st.st_mode & libc::S_IFMT) != libc::S_IFREG
        || st.st_uid != unsafe { libc::geteuid() }
        || (st.st_mode & 0o077) != 0
        || st.st_size <= 0
        || (st.st_size as usize) > limit
    {
        return Err(Problem::invalid("invalid agent policy or receipt"));
    }
    let mut data = vec![0u8; st.st_size as usize];
    let mut off = 0usize;
    while off < data.len() {
        let n = unsafe {
            libc::read(
                file.as_raw_fd(),
                data[off..].as_mut_ptr().cast::<libc::c_void>(),
                data.len() - off,
            )
        };
        if n < 0 {
            if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            return Err(Problem::invalid("invalid agent policy or receipt"));
        }
        if n == 0 {
            return Err(Problem::invalid("invalid agent policy or receipt"));
        }
        off += n as usize;
    }
    let val: Value = serde_json::from_slice(&data)
        .map_err(|_| Problem::invalid("invalid agent policy or receipt"))?;
    if !val.is_object() {
        return Err(Problem::invalid("invalid agent policy or receipt"));
    }
    Ok(Some(val))
}

pub fn load_agent_profiles(state_dir: &Path) -> Result<BTreeMap<String, AgentProfile>, Problem> {
    let mut result = BTreeMap::new();
    let path_str = state_dir.join("agent-profiles.json").to_string_lossy().into_owned();
    let Some(doc) = read_private_json(libc::AT_FDCWD, &path_str, 65536)? else {
        return Ok(result);
    };
    let obj = doc
        .as_object()
        .ok_or_else(|| Problem::invalid("invalid agent policy"))?;
    let profiles = obj
        .get("profiles")
        .and_then(|v| v.as_array())
        .ok_or_else(|| Problem::invalid("invalid agent policy"))?;
    if obj.len() != 1 || profiles.len() > 64 {
        return Err(Problem::invalid("invalid agent policy"));
    }
    for v in profiles {
        let vo = v
            .as_object()
            .ok_or_else(|| Problem::invalid("invalid agent profile"))?;
        if vo.len() != 6 {
            return Err(Problem::invalid("invalid agent profile"));
        }
        let id = vo
            .get("profile_id")
            .and_then(|x| x.as_str())
            .ok_or_else(|| Problem::invalid("invalid profile_id"))?
            .to_string();
        let label = vo
            .get("label")
            .and_then(|x| x.as_str())
            .ok_or_else(|| Problem::invalid("invalid label"))?
            .to_string();
        let harness = vo
            .get("harness")
            .and_then(|x| x.as_str())
            .ok_or_else(|| Problem::invalid("invalid harness"))?
            .to_string();
        let executable = vo
            .get("executable")
            .and_then(|x| x.as_str())
            .ok_or_else(|| Problem::invalid("invalid executable"))?
            .to_string();
        let cwd = vo
            .get("cwd")
            .and_then(|x| x.as_str())
            .ok_or_else(|| Problem::invalid("invalid cwd"))?
            .to_string();
        if id.is_empty()
            || id.len() > 64
            || label.is_empty()
            || label.len() > 128
            || result.contains_key(&id)
            || !id
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.'))
            || !label.bytes().all(|b| b >= 32 && b != 127)
            || !matches!(harness.as_str(), "codex" | "claude" | "agy")
            || cwd.contains('\0')
            || executable.contains('\0')
            || !Path::new(&cwd).is_absolute()
            || !Path::new(&executable).is_absolute()
            || Path::new(&executable)
                .file_name()
                .map(|n| n.to_string_lossy() != harness)
                .unwrap_or(true)
        {
            return Err(Problem::invalid("invalid agent profile"));
        }
        let allowed = vo
            .get("space_ids")
            .and_then(|x| x.as_array())
            .ok_or_else(|| Problem::invalid("invalid space_ids"))?;
        if allowed.is_empty() || allowed.len() > 128 {
            return Err(Problem::invalid("invalid space_ids"));
        }
        let mut spaces = BTreeSet::new();
        for item in allowed {
            let sid = item
                .as_str()
                .and_then(|s| {
                    s.parse::<u64>()
                        .ok()
                        .filter(|&v| v > 0 && v.to_string() == s)
                })
                .ok_or_else(|| Problem::invalid("invalid space_id in profile"))?;
            spaces.insert(sid);
        }
        result.insert(
            id.clone(),
            AgentProfile {
                id,
                label,
                harness,
                executable,
                cwd,
                spaces,
            },
        );
    }
    Ok(result)
}

/// Receipts are never expired (see docs/agent-v1.md): removing one defeats
/// duplicate protection for that request. New reservations fail closed here.
const LEDGER_CAPACITY: usize = 16384;

pub struct AgentLedger {
    dir: OwnedFd,
    count: usize,
}

impl AgentLedger {
    pub fn open(state_dir: &Path) -> Result<Self, Problem> {
        private_directory(state_dir)?;
        let req_dir = state_dir.join("agent-requests");
        private_directory(&req_dir)?;
        let cdir = CString::new(req_dir.as_os_str().as_encoded_bytes())
            .map_err(|_| Problem::invalid("invalid agent-requests dir"))?;
        let raw = unsafe {
            libc::open(
                cdir.as_ptr(),
                libc::O_DIRECTORY | libc::O_CLOEXEC | libc::O_NOFOLLOW,
            )
        };
        if raw < 0 {
            return Err(Problem::io("open agent-requests dir failed"));
        }
        let dir = unsafe { OwnedFd::from_raw_fd(raw) };
        // A `<key>.new` file is a receipt update that a crash interrupted
        // before its rename. The reservation under `<key>` is still there and
        // still says the outcome is uncertain, so the leftover is discarded;
        // keeping it would make every later update of that key fail.
        let mut count = 0usize;
        if let Ok(entries) = fs::read_dir(&req_dir) {
            for entry in entries.flatten() {
                let name = entry.file_name();
                if name.as_encoded_bytes().ends_with(b".new") {
                    let _ = fs::remove_file(entry.path());
                } else {
                    count += 1;
                }
            }
        }
        Ok(Self { dir, count })
    }

    /// Reservations held and the number at which new ones are refused.
    pub fn usage(&self) -> (usize, usize) {
        (self.count, LEDGER_CAPACITY)
    }

    pub fn key(actor: &AgentActor, request_id: &str) -> String {
        let arr = json!([actor.subject, request_id]).to_string();
        sha256_hex(arr.as_bytes())
    }

    pub fn lookup(&self, key: &str) -> Result<Option<Value>, Problem> {
        read_private_json(self.dir.as_raw_fd(), key, 4096)
    }

    fn write_synced(&self, name: &str, receipt: &Value) -> Result<(), Problem> {
        let data = receipt.to_string();
        if data.len() > 4096 {
            return Err(Problem::invalid("agent receipt exceeds 4096 bytes"));
        }
        let cname = CString::new(name).map_err(|_| Problem::invalid("invalid ledger key"))?;
        let raw = unsafe {
            libc::openat(
                self.dir.as_raw_fd(),
                cname.as_ptr(),
                libc::O_WRONLY | libc::O_CREAT | libc::O_EXCL | libc::O_NOFOLLOW | libc::O_CLOEXEC,
                0o600,
            )
        };
        if raw < 0 {
            return Err(Problem::io("reserve agent request failed"));
        }
        let f = unsafe { OwnedFd::from_raw_fd(raw) };
        let bytes = data.as_bytes();
        let mut off = 0usize;
        while off < bytes.len() {
            let n = unsafe {
                libc::write(
                    f.as_raw_fd(),
                    bytes[off..].as_ptr().cast::<libc::c_void>(),
                    bytes.len() - off,
                )
            };
            if n < 0 {
                if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                return Err(Problem::io("store agent request failed"));
            }
            if n == 0 {
                return Err(Problem::io("store agent request short write"));
            }
            off += n as usize;
        }
        let _ = unsafe { libc::fsync(f.as_raw_fd()) };
        Ok(())
    }

    pub fn reserve(&mut self, key: &str, receipt: &Value) -> Result<(), Problem> {
        if self.count >= LEDGER_CAPACITY {
            return Err(Problem::limit("agent request ledger full"));
        }
        self.write_synced(key, receipt)?;
        self.count += 1;
        let _ = unsafe { libc::fsync(self.dir.as_raw_fd()) };
        Ok(())
    }

    pub fn finish(&self, key: &str, receipt: &Value) -> Result<(), Problem> {
        let tmp = format!("{key}.new");
        self.write_synced(&tmp, receipt)?;
        let ctmp = CString::new(tmp.as_str()).unwrap();
        let ckey = CString::new(key).unwrap();
        if unsafe { libc::renameat(self.dir.as_raw_fd(), ctmp.as_ptr(), self.dir.as_raw_fd(), ckey.as_ptr()) } != 0 {
            let _ = unsafe { libc::unlinkat(self.dir.as_raw_fd(), ctmp.as_ptr(), 0) };
            return Err(Problem::io("commit agent receipt failed"));
        }
        let _ = unsafe { libc::fsync(self.dir.as_raw_fd()) };
        Ok(())
    }
}
