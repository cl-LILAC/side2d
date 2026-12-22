//! MCP workspace responses. Keep wire leaf indices stable for subsequent edits,
//! even when a caller can only see a subset of a tab's sessions.

use std::collections::{BTreeMap, BTreeSet};

use serde_json::{json, Value};
use side2_core::{allows_host, allows_session, allows_space, has_scopes, CallerContext, Scope};
use side2_proto::{FleetPeerState, PaneKind, SessionId, WorkspaceState};
use side2_vt::agent_state_name;

use crate::server::DaemonServer;

fn focused_session(ws: &WorkspaceState, caller: &CallerContext) -> Option<SessionId> {
    let sp = ws
        .spaces
        .iter()
        .find(|s| s.space_id == ws.active_space_id)?;
    let tab = ws
        .tabs
        .iter()
        .find(|t| t.space_id == sp.space_id && t.tab_id == sp.active_tab_id)?;
    let node = tab.nodes.get(tab.active_leaf as usize)?;
    (!node.is_split
        && node.kind == PaneKind::Terminal
        && allows_session(caller, node.session_id.0, Some(sp.space_id.0)))
    .then_some(node.session_id)
}

impl DaemonServer {
    pub(crate) fn mcp_list_terminals(&mut self, caller: &CallerContext) -> Value {
        // Resolve probes before borrowing the workspace and build the location
        // index once, instead of scanning every tab for every session.
        let ids: Vec<_> = self.terminals.keys().copied().collect();
        let agents: BTreeMap<_, _> = ids
            .into_iter()
            .filter_map(|id| self.resolved_status(id).map(|ag| (id, ag)))
            .collect();
        let ws = self.store.workspace();
        let spaces: BTreeMap<_, _> = ws.spaces.iter().map(|s| (s.space_id, s)).collect();
        let mut locations = BTreeMap::new();
        for tab in &ws.tabs {
            for n in &tab.nodes {
                if !n.is_split && n.kind == PaneKind::Terminal && n.session_id.0 != 0 {
                    locations.insert(n.session_id, (tab, n));
                }
            }
        }
        let mut list = Vec::new();
        for (&sid, t) in &self.terminals {
            let loc = locations.get(&sid);
            if !allows_session(caller, sid.0, loc.map(|(tab, _)| tab.space_id.0)) {
                continue;
            }
            let mut item = json!({
                "session_id": sid.0, "cols": t.summary.cols, "rows": t.summary.rows,
                "alive": t.summary.alive, "exit_status": t.summary.exit_status,
                "attention": t.attention, "unread": t.unread,
            });
            if let Some(ag) = agents.get(&sid) {
                item["agent_status"] = json!({
                    "state": agent_state_name(ag.state), "source": ag.source, "detail": ag.detail,
                    "harness": ag.harness, "external_session_id": ag.external_session_id, "seq": ag.seq,
                });
            }
            if let Some((tab, node)) = loc {
                let sp = spaces.get(&tab.space_id);
                item["space_id"] = json!(tab.space_id.0);
                item["space_name"] = json!(sp.map_or("", |s| &s.name));
                item["tab_id"] = json!(tab.tab_id.0);
                item["tab_title"] = json!(tab.title);
                item["cwd"] = json!(if node.keep.cwd.is_empty() {
                    sp.map_or("", |s| s.cwd.as_str())
                } else {
                    &node.keep.cwd
                });
                if !node.pane_name.is_empty() {
                    item["pane_name"] = json!(node.pane_name);
                }
                if !node.keep.template_name.is_empty() {
                    item["template"] = json!(node.keep.template_name);
                }
            }
            list.push(item);
        }
        json!({
            "terminals": list,
            "focused_session_id": focused_session(ws, caller).unwrap_or_default().0,
        })
    }

    pub(crate) fn mcp_list_spaces(
        &mut self,
        caller: &CallerContext,
        caller_sid: SessionId,
    ) -> Value {
        let mut agents = BTreeMap::new();
        let show_status =
            has_scopes(caller, Scope::TERM_META) || has_scopes(caller, Scope::TERM_READ);
        if show_status {
            let ids: Vec<_> = self.terminals.keys().copied().collect();
            for sid in ids {
                if let Some(ag) = self.resolved_status(sid) {
                    agents.insert(sid, ag);
                }
            }
        }
        let ws = self.store.workspace();
        let mut spaces = Vec::new();
        let mut visible_caller = 0;
        let tab_map: BTreeMap<_, _> = ws.tabs.iter().map(|t| (t.tab_id, t)).collect();
        for sp in &ws.spaces {
            if !allows_space(caller, sp.space_id.0) {
                continue;
            }
            let mut tabs = Vec::new();
            let mut seen = BTreeSet::new();
            let mut active_tab = 0;
            let ordered = sp
                .tab_order
                .iter()
                .filter_map(|id| tab_map.get(id).copied());
            for tab in ordered.chain(&ws.tabs) {
                if tab.space_id != sp.space_id || !seen.insert(tab.tab_id) {
                    continue;
                }
                let mut panes = Vec::new();
                let mut active_leaf = None;
                for (i, node) in tab.nodes.iter().enumerate() {
                    if node.is_split {
                        continue;
                    }
                    let sid = node.session_id;
                    let mut p = json!({"leaf_index": i, "pane_name": node.pane_name});
                    match node.kind {
                        PaneKind::Terminal => {
                            if !allows_session(caller, sid.0, Some(sp.space_id.0)) {
                                continue;
                            }
                            if sid == caller_sid {
                                visible_caller = sid.0;
                            }
                            p["kind"] = json!("terminal");
                            p["session_id"] = json!(sid.0);
                            p["cwd"] = json!(if node.keep.cwd.is_empty() {
                                &sp.cwd
                            } else {
                                &node.keep.cwd
                            });
                            if !node.keep.template_name.is_empty() {
                                p["template"] = json!(node.keep.template_name);
                            }
                            if !node.keep.harness.is_empty() {
                                p["harness"] = json!(node.keep.harness);
                            }
                            if let Some(ag) = agents.get(&sid) {
                                p["agent_state"] = json!(agent_state_name(ag.state));
                                if !ag.harness.is_empty() {
                                    p["harness"] = json!(ag.harness);
                                }
                            }
                            if let Some(t) = self.terminals.get(&sid).filter(|_| show_status) {
                                p["alive"] = json!(t.summary.alive);
                                p["exit_status"] = json!(t.summary.exit_status);
                            }
                        }
                        PaneKind::Editor => {
                            p["kind"] = json!("editor");
                            p["buffer_id"] = json!(node.buffer_id.0);
                        }
                        PaneKind::Custom => p["kind"] = json!("custom"),
                    }
                    if active_leaf.is_none() || i == tab.active_leaf as usize {
                        active_leaf = Some(i);
                    }
                    panes.push(p);
                }
                if panes.is_empty() && !caller.allowed_session_ids.is_empty() {
                    continue;
                }
                if tab.tab_id == sp.active_tab_id {
                    active_tab = tab.tab_id.0;
                }
                tabs.push(json!({
                    "tab_id": tab.tab_id.0, "space_id": tab.space_id.0,
                    "title": tab.title, "pinned": tab.pinned,
                    "active_leaf": active_leaf.unwrap_or(0), "active_shell_index": active_leaf.unwrap_or(0),
                    "panes": panes, "shells": panes,
                }));
            }
            spaces.push(json!({
                "space_id": sp.space_id.0, "name": sp.name, "cwd": sp.cwd,
                "active_tab_id": active_tab, "tabs": tabs,
            }));
        }
        let mut fleet_hosts = Vec::new();
        if has_scopes(caller, Scope::FLEET_READ) {
            for fp in self.fleet.list_peers() {
                if !allows_host(caller, &fp.id) {
                    continue;
                }
                let state = match fp.state {
                    FleetPeerState::Disconnected => "disconnected",
                    FleetPeerState::Connecting => "connecting",
                    FleetPeerState::Connected => "connected",
                    FleetPeerState::Reconnecting => "reconnecting",
                };
                fleet_hosts.push(json!({
                    "id": fp.id, "label": fp.label, "state": state, "rtt_ms": fp.rtt_ms,
                    "transport": fp.transport, "active_target": fp.active_target,
                    "spaces": fp.workspace.spaces.len(), "terminals": fp.terminals.len(),
                }));
            }
        }
        json!({
            "host": self.local_host, "workspace_rev": ws.workspace_rev,
            "active_space_id": if allows_space(caller, ws.active_space_id.0) { ws.active_space_id.0 } else { 0 },
            "caller_session_id": visible_caller,
            "focused_session_id": focused_session(ws, caller).unwrap_or_default().0,
            "spaces": spaces, "fleet_hosts": fleet_hosts,
        })
    }
}
