//! MCP workspace mutations. Resolve grants and launch arguments before any side
//! effects. A held shell may finish starting after other edits, so carry stable
//! target ids across the handshake, never a stale copy of the tab.

use std::path::Path;
use std::rc::Rc;

use serde_json::{json, Value};
use side2_core::{allows_session, allows_space, has_scopes, CallerContext, ReapPaneAction, Scope};
use side2_proto::{
    encode, KeepSpec, Label, Message, Packet, PaneKind, Problem, RequestId, SessionId, SpaceCreate,
    SpaceId, SplitNode, TabCreate, TabId, TabState, TabUpdate, TerminalCreate, WorkspaceState,
    WorkspaceStateUpdated,
};

use crate::exec_shell::exec_shell_argv;
use crate::holder::ReplyTo;
use crate::mcp::{mcp_response, mcp_tool_error, mcp_tool_result};
use crate::server::DaemonServer;

pub(crate) fn needs_workspace_capability(name: &str, args: &Value) -> bool {
    match name {
        "side2_close_tab" | "side2_close_pane" => {
            args.get("terminate_terminal").is_some() || args.get("terminate_terminals").is_some()
        }
        "side2_create_space" | "side2_create_tab" | "side2_add_shell" | "side2_split_pane" => {
            args.get("keep").is_some()
                || args
                    .get("template")
                    .is_some_and(|t| t != "none" && t != "shell")
                || args.get("path").is_some()
                || args.get("kind").is_some_and(|k| k != "terminal")
                || (name == "side2_create_space"
                    && (!args["argv"].is_null() || !args["command"].is_null()))
        }
        _ => false,
    }
}

fn string<'a>(args: &'a Value, key: &str) -> Result<&'a str, Problem> {
    match args.get(key) {
        None | Some(Value::Null) => Ok(""),
        Some(Value::String(s)) if !s.contains('\0') => Ok(s),
        _ => Err(Problem::invalid(format!("invalid {key}"))),
    }
}

fn flag(args: &Value, key: &str, default: bool) -> Result<bool, Problem> {
    match args.get(key) {
        None => Ok(default),
        Some(Value::Bool(value)) => Ok(*value),
        _ => Err(Problem::invalid(format!("{key} must be a boolean"))),
    }
}

fn number(args: &Value, key: &str) -> Result<Option<u64>, Problem> {
    match args.get(key) {
        None | Some(Value::Null) => Ok(None),
        Some(v) => v
            .as_u64()
            .filter(|&n| n > 0 || key == "leaf_index")
            .map(Some)
            .ok_or_else(|| Problem::invalid(format!("invalid {key}"))),
    }
}

fn launch_cwd(explicit: &str, fallback: &str) -> Result<String, Problem> {
    let home = std::env::var("HOME").unwrap_or_default();
    let cwd = if explicit.is_empty() {
        fallback
    } else {
        explicit
    };
    let expanded = if (cwd == "~" || cwd.starts_with("~/")) && !home.is_empty() {
        format!("{home}{}", &cwd[1..])
    } else {
        cwd.to_owned()
    };
    if expanded.len() <= 4096 && Path::new(&expanded).is_dir() {
        return Ok(expanded);
    }
    if !explicit.is_empty() {
        return Err(Problem::invalid("cwd is not an existing directory"));
    }
    if Path::new(&home).is_dir() {
        return Ok(home);
    }
    Ok(std::env::current_dir()
        .ok()
        .and_then(|p| p.into_os_string().into_string().ok())
        .unwrap_or_else(|| "/".into()))
}

fn command_title(cmd: &str) -> &str {
    Path::new(cmd.split_whitespace().next().unwrap_or_default())
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("Command")
}

fn shell_spec(args: &Value, cwd: String) -> Result<(KeepSpec, String), Problem> {
    if !matches!(string(args, "kind")?, "" | "terminal") || !string(args, "path")?.is_empty() {
        return Err(Problem::invalid("only terminal panes are supported"));
    }
    let template = string(args, "template")?;
    let command = string(args, "command")?;
    let argv = args.get("argv").filter(|v| !v.is_null());
    if [argv.is_some(), !command.is_empty(), !template.is_empty()]
        .into_iter()
        .filter(|x| *x)
        .count()
        > 1
    {
        return Err(Problem::invalid(
            "argv, command and template are mutually exclusive",
        ));
    }

    let mut keep = KeepSpec {
        enabled: flag(args, "keep", argv.is_none() && command.is_empty())?,
        cwd,
        ..Default::default()
    };
    let title = if let Some(argv) = argv {
        let arr = argv
            .as_array()
            .filter(|a| (1..=64).contains(&a.len()))
            .ok_or_else(|| Problem::invalid("argv must contain 1..64 strings"))?;
        for arg in arr {
            let arg = arg
                .as_str()
                .filter(|s| s.len() <= 4096 && !s.contains('\0'))
                .ok_or_else(|| Problem::invalid("invalid argv entry"))?;
            keep.argv.push(arg.to_owned());
        }
        if keep.argv[0].is_empty() {
            return Err(Problem::invalid("empty argv[0]"));
        }
        command_title(&keep.argv[0]).to_owned()
    } else if !command.is_empty() {
        if command.len() > 8192 {
            return Err(Problem::invalid("command too long"));
        }
        let shell = if Path::new("/bin/bash").is_file() {
            "/bin/bash"
        } else {
            "/bin/sh"
        };
        keep.argv = vec![shell.into(), "-lc".into(), command.into()];
        command_title(command).to_owned()
    } else {
        let (name, title) = match template {
            "" | "shell" => ("shell", "Shell"),
            "claude" => ("claude", "Claude"),
            "codex" => ("codex", "Codex"),
            "agy" => ("agy", "Antigravity"),
            "nanocoder" => ("nanocoder", "Nanocoder"),
            _ => return Err(Problem::invalid("unknown terminal template")),
        };
        keep.template_name = name.to_owned();
        if name != "shell" {
            keep.harness = name.to_owned();
            keep.argv.push(name.to_owned());
        }
        title.to_owned()
    };
    Ok((keep, title))
}

fn locate(ws: &WorkspaceState, sid: SessionId) -> Option<(&TabState, usize)> {
    if sid.0 == 0 {
        return None;
    }
    ws.tabs.iter().find_map(|t| {
        t.nodes
            .iter()
            .position(|n| !n.is_split && n.kind == PaneKind::Terminal && n.session_id == sid)
            .map(|idx| (t, idx))
    })
}

fn target_shell<'a>(
    ws: &'a WorkspaceState,
    args: &Value,
    default: Option<SessionId>,
) -> Result<(&'a TabState, usize), Problem> {
    let tid = number(args, "tab_id")?.map(TabId);
    let leaf = number(args, "leaf_index")?;
    let (tab, idx) = if let Some(sid) = number(args, "session_id")? {
        let (tab, idx) =
            locate(ws, SessionId(sid)).ok_or_else(|| Problem::missing("unknown session_id"))?;
        if tid.is_some_and(|id| id != tab.tab_id) || leaf.is_some_and(|n| n != idx as u64) {
            return Err(Problem::invalid(
                "terminal does not match the requested pane",
            ));
        }
        (tab, idx)
    } else if let Some(tid) = tid {
        let tab = ws
            .tabs
            .iter()
            .find(|t| t.tab_id == tid)
            .ok_or_else(|| Problem::missing("unknown tab"))?;
        (tab, leaf.unwrap_or(tab.active_leaf as u64) as usize)
    } else if let Some(bound) = default {
        if let Some(loc) = locate(ws, bound) {
            loc
        } else {
            let active = ws.spaces.iter().find(|s| s.space_id == ws.active_space_id);
            let tab = active
                .and_then(|s| ws.tabs.iter().find(|t| t.tab_id == s.active_tab_id))
                .or_else(|| ws.tabs.first())
                .ok_or_else(|| Problem::missing("no tab available"))?;
            (tab, tab.active_leaf as usize)
        }
    } else {
        return Err(Problem::invalid("provide session_id or tab_id"));
    };
    if !tab.nodes.get(idx).is_some_and(|n| !n.is_split) {
        return Err(Problem::invalid("invalid leaf_index"));
    }
    Ok((tab, idx))
}

#[derive(Debug, Clone)]
enum Target {
    Space(String),
    Tab(SpaceId),
    Shell {
        tab: TabId,
        space: SpaceId,
        split: Option<(&'static str, f64)>,
    },
}

#[derive(Debug, Clone)]
pub(crate) struct PendingEdit {
    pub owner: u64,
    pub rid: RequestId,
    pub rpc_id: Value,
    target: Target,
    title: String,
    keep: KeepSpec,
    focus: bool,
}

impl DaemonServer {
    fn emit_mcp_workspace(&mut self) {
        let state = self.store.workspace().clone();
        self.emit(
            Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state }),
            None,
        );
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn start_mcp_edit(
        &mut self,
        owner: u64,
        rid: RequestId,
        rpc_id: Value,
        caller: &CallerContext,
        bound: SessionId,
        name: &str,
        args: &Value,
    ) -> Result<Option<Value>, Problem> {
        if !has_scopes(caller, Scope::WORKSPACE_WRITE) || !caller.allowed_session_ids.is_empty() {
            return Err(Problem::invalid(
                "permission_denied: workspace creation not allowed",
            ));
        }
        let focus = flag(args, "focus", false)?;
        let ws = self.store.workspace();
        let creating_space = name == "side2_create_space";
        let empty = creating_space && args["template"] == "none";
        if !empty && !has_scopes(caller, Scope::TERM_LIFECYCLE) {
            return Err(Problem::invalid(
                "permission_denied: requires term:lifecycle",
            ));
        }
        if !empty && !matches!(name, "side2_add_shell" | "side2_split_pane") && ws.tabs.len() >= 512
        {
            return Err(Problem::limit("too many tabs"));
        }
        let mut fallback = "";
        let target = if creating_space {
            let name = string(args, "name")?.trim();
            if name.is_empty() || name.len() > 128 {
                return Err(Problem::invalid("name must be 1..128 bytes"));
            }
            Target::Space(name.into())
        } else if name == "side2_create_tab" {
            let space_name = string(args, "space_name")?;
            let target = if let Some(id) = number(args, "space_id")? {
                Some(SpaceId(id))
            } else if !space_name.is_empty() {
                let space = ws
                    .spaces
                    .iter()
                    .find(|s| s.name == space_name)
                    .ok_or_else(|| Problem::missing("unknown space_name"))?;
                Some(space.space_id)
            } else if let Some((tab, idx)) = locate(ws, bound) {
                fallback = &tab.nodes[idx].keep.cwd;
                Some(tab.space_id)
            } else {
                ws.spaces
                    .iter()
                    .find(|s| s.space_id == ws.active_space_id)
                    .or_else(|| ws.spaces.first())
                    .map(|s| s.space_id)
            };
            target
                .map(Target::Tab)
                .unwrap_or_else(|| Target::Space("default".into()))
        } else {
            let (tab, idx) = target_shell(ws, args, Some(bound))?;
            if tab.nodes.len() >= 64 {
                return Err(Problem::limit("tab shell limit reached"));
            }
            fallback = &tab.nodes[idx].keep.cwd;
            let split = if name == "side2_split_pane" {
                let direction = match string(args, "direction")?.to_ascii_lowercase().as_str() {
                    "down" | "horizontal" => "down",
                    _ => "right",
                };
                let ratio = match args.get("ratio") {
                    None => 0.5,
                    Some(v) => v
                        .as_f64()
                        .ok_or_else(|| Problem::invalid("invalid ratio"))?,
                };
                Some((direction, ratio))
            } else {
                None
            };
            Target::Shell {
                tab: tab.tab_id,
                space: tab.space_id,
                split,
            }
        };
        match &target {
            Target::Space(_) => {
                if !caller.allowed_space_ids.is_empty() {
                    return Err(Problem::invalid("permission_denied: cannot create a space"));
                }
                if ws.spaces.len() >= 64 {
                    return Err(Problem::limit("too many spaces"));
                }
            }
            Target::Tab(space) | Target::Shell { space, .. } => {
                if !allows_space(caller, space.0) {
                    return Err(Problem::invalid(
                        "permission_denied: target space not allowed",
                    ));
                }
                let sp = ws
                    .spaces
                    .iter()
                    .find(|s| s.space_id == *space)
                    .ok_or_else(|| Problem::missing("unknown space"))?;
                if fallback.is_empty() {
                    fallback = &sp.cwd;
                }
            }
        }
        let cwd = launch_cwd(string(args, "cwd")?, fallback)?;
        if empty {
            if !args["argv"].is_null() || !string(args, "command")?.is_empty() {
                return Err(Problem::invalid("template none cannot start a command"));
            }
            let Target::Space(name) = target else {
                unreachable!()
            };
            let sp = self.store.space_create(
                &SpaceCreate {
                    name,
                    cwd,
                    ..Default::default()
                },
                focus,
            )?;
            self.emit_mcp_workspace();
            return Ok(Some(
                json!({"host": self.local_host, "space_id": sp.space_id.0,
                "name": sp.name, "cwd": sp.cwd, "focused": focus}),
            ));
        }
        let (keep, default_title) = shell_spec(args, cwd)?;
        let mut title = string(args, "title")?.trim().to_owned();
        if matches!(target, Target::Shell { .. }) {
            let name = string(args, "name")?.trim();
            if !name.is_empty() {
                title = name.into();
            }
        } else if title.is_empty() {
            title = default_title;
        }
        if title.len() > 256 {
            return Err(Problem::invalid("tab or shell name too long"));
        }
        let spawn_argv = if keep.enabled && !keep.argv.is_empty() {
            exec_shell_argv(&keep.argv)
        } else {
            keep.argv.clone()
        };
        let req = TerminalCreate {
            cols: 80,
            rows: 24,
            cwd: keep.cwd.clone(),
            argv: spawn_argv,
        };
        let edit = PendingEdit {
            owner,
            rid,
            rpc_id,
            target,
            title,
            keep,
            focus,
        };
        if self.use_holders {
            self.start_async_holder_create(ReplyTo::McpEdit(Box::new(edit)), &req)?;
            Ok(None)
        } else {
            let created = self.create_terminal(&req, None)?;
            self.apply_mcp_edit(edit, created.session_id).map(Some)
        }
    }

    pub(crate) fn complete_mcp_edit(&mut self, edit: PendingEdit, msg: Message) {
        let PendingEdit {
            owner,
            rid,
            ref rpc_id,
            ..
        } = edit;
        let rpc_id = rpc_id.clone();
        // The launch was accepted. Finish placing it even if the bridge has
        // disconnected. Only the original connection may receive the result.
        let result = match msg {
            Message::TerminalCreated(created) => self.apply_mcp_edit(edit, created.session_id),
            Message::ErrorResponse(e) => Err(Problem::new(e.code, e.message)),
            _ => Err(Problem::io("unexpected terminal launch reply")),
        };
        let Some(fd) = self.find_ipc_client_by_cookie(owner) else {
            return;
        };
        let reply = match result {
            Ok(value) => mcp_response(&rpc_id, mcp_tool_result(value, false)),
            Err(e) => mcp_tool_error(&rpc_id, &e),
        };
        if let Ok(raw) = encode(&Packet {
            request_id: rid,
            message: Message::McpResponse(reply),
        }) {
            self.enqueue_to(fd, Rc::new(raw));
        }
    }

    fn apply_mcp_edit(&mut self, edit: PendingEdit, sid: SessionId) -> Result<Value, Problem> {
        let result = self.place_mcp_terminal(edit, sid);
        if result.is_ok() {
            self.emit_mcp_workspace();
        } else {
            self.destroy_terminal(sid, ReapPaneAction::None, "mcp_workspace_failed");
        }
        result
    }

    fn place_mcp_terminal(&mut self, edit: PendingEdit, sid: SessionId) -> Result<Value, Problem> {
        let PendingEdit {
            target,
            title,
            keep,
            focus,
            ..
        } = edit;
        let mut output = json!({"host": self.local_host, "kind": "terminal", "focused": focus,
            "session_id": sid.0, "cwd": keep.cwd, "leaf_index": 0});
        let mut leaf = SplitNode {
            ratio_milli: 500,
            kind: PaneKind::Terminal,
            session_id: sid,
            keep,
            ..Default::default()
        };
        let tab = match target {
            Target::Shell { tab, space, split } => {
                let mut current = self
                    .store
                    .workspace()
                    .tabs
                    .iter()
                    .find(|t| t.tab_id == tab && t.space_id == space)
                    .cloned()
                    .ok_or_else(|| Problem::missing("target tab no longer exists"))?;
                let idx = current.nodes.len() as u32;
                output["leaf_index"] = json!(idx);
                output["shell_index"] = json!(idx);
                output["pane_name"] = json!(title);
                leaf.pane_name = title;
                current.nodes.push(leaf);
                if split.is_none() || focus {
                    current.active_leaf = idx;
                }
                if let Some((direction, ratio)) = split {
                    output["direction"] = json!(direction);
                    output["ratio"] = json!(ratio);
                }
                self.store
                    .tab_update_with_focus(&tab_update(current), focus)?
            }
            target => {
                let mut tab = TabCreate {
                    title,
                    ..Default::default()
                };
                if !leaf.keep.template_name.is_empty() {
                    tab.labels.push(Label {
                        key: "template".into(),
                        value: leaf.keep.template_name.clone(),
                    });
                }
                tab.nodes.push(leaf);
                output["title"] = json!(tab.title);
                match target {
                    Target::Tab(space) => {
                        tab.space_id = space;
                        self.store.tab_create(&tab, focus)?
                    }
                    Target::Space(name) => {
                        output["name"] = json!(name);
                        let space = SpaceCreate {
                            name,
                            cwd: tab.nodes[0].keep.cwd.clone(),
                            ..Default::default()
                        };
                        self.store.space_create_with_tab(&space, tab, focus)?
                    }
                    Target::Shell { .. } => unreachable!(),
                }
            }
        };
        output["tab_id"] = json!(tab.tab_id.0);
        output["space_id"] = json!(tab.space_id.0);
        output["active_leaf"] = json!(tab.active_leaf);
        if let Some(space) = self
            .store
            .workspace()
            .spaces
            .iter()
            .find(|s| s.space_id == tab.space_id)
        {
            output["space_name"] = json!(space.name);
        }
        Ok(output)
    }

    pub(crate) fn close_mcp_target(
        &mut self,
        caller: &CallerContext,
        whole_tab: bool,
        args: &Value,
    ) -> Result<Value, Problem> {
        if !has_scopes(caller, Scope::WORKSPACE_WRITE) {
            return Err(Problem::invalid(
                "permission_denied: requires workspace:write",
            ));
        }
        let field = if whole_tab {
            "terminate_terminals"
        } else {
            "terminate_terminal"
        };
        let wrong = if whole_tab {
            "terminate_terminal"
        } else {
            "terminate_terminals"
        };
        if args.get(wrong).is_some() {
            return Err(Problem::invalid(format!("use {field} for this operation")));
        }
        let terminate = flag(args, field, true)?;
        let ws = self.store.workspace();
        let (mut tab, leaf) = if whole_tab {
            let id = number(args, "tab_id")?.ok_or_else(|| Problem::invalid("missing tab_id"))?;
            let tab = ws
                .tabs
                .iter()
                .find(|t| t.tab_id.0 == id)
                .ok_or_else(|| Problem::missing("unknown tab_id"))?;
            (tab.clone(), None)
        } else {
            let (tab, idx) = target_shell(ws, args, None)?;
            (tab.clone(), Some(idx))
        };
        let sessions: Vec<_> = tab
            .nodes
            .iter()
            .enumerate()
            .filter(|(i, n)| {
                leaf.is_none_or(|idx| idx == *i)
                    && !n.is_split
                    && n.kind == PaneKind::Terminal
                    && n.session_id.0 != 0
            })
            .map(|(_, n)| n.session_id)
            .collect();
        if !allows_space(caller, tab.space_id.0)
            || sessions
                .iter()
                .any(|sid| !allows_session(caller, sid.0, Some(tab.space_id.0)))
            || (sessions.is_empty() && !caller.allowed_session_ids.is_empty())
            || (terminate && !sessions.is_empty() && !has_scopes(caller, Scope::TERM_LIFECYCLE))
        {
            return Err(Problem::invalid(
                "permission_denied: cannot close this target",
            ));
        }
        let mut output =
            json!({"host": self.local_host, "space_id": tab.space_id.0, "tab_id": tab.tab_id.0});
        if let Some(idx) = leaf {
            tab.nodes.remove(idx);
            output["closed_leaf_index"] = json!(idx);
            output["closed_session_id"] = json!(sessions.first().map_or(0, |s| s.0));
            output["closed_tab"] = json!(tab.nodes.is_empty());
            output["remaining_leaves"] = json!(tab.nodes.len());
            if tab.nodes.is_empty() {
                self.store.tab_close(tab.tab_id)?;
            } else {
                if tab.active_leaf as usize > idx {
                    tab.active_leaf -= 1;
                }
                tab.active_leaf = tab.active_leaf.min(tab.nodes.len() as u32 - 1);
                self.store.tab_update(&tab_update(tab))?;
            }
        } else {
            self.store.tab_close(tab.tab_id)?;
            output["closed_sessions"] = if terminate {
                json!(sessions.iter().map(|s| s.0).collect::<Vec<_>>())
            } else {
                json!([])
            };
        }
        if terminate {
            for sid in sessions {
                if self.terminals.contains_key(&sid) {
                    self.destroy_terminal(sid, ReapPaneAction::None, "mcp_close");
                }
            }
        }
        self.emit_mcp_workspace();
        Ok(output)
    }
}

fn tab_update(tab: TabState) -> TabUpdate {
    TabUpdate {
        tab_id: tab.tab_id,
        title: tab.title,
        pinned: tab.pinned,
        active_leaf: tab.active_leaf,
        nodes: tab.nodes,
        labels: tab.labels,
        meta_json: tab.meta_json,
    }
}
