//! `mesh.*` WS v2 RPCs (with single-slot async worker + `--self-check` +
//! detached updater apply), remote WS v2 fleet routing, `PeerBinding` streaming,
//! and `FleetAction` draining on `DaemonServer`.

use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::io::Read;
use std::os::fd::RawFd;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{mpsc, Arc, Mutex, OnceLock};
use std::thread;

use base64::Engine as _;
use serde_json::{json, Value};
use side2_core::{
    allows_host, allows_session, allows_space, canonical_signed_manifest_json,
    config_apply_status_name, current_release_version, current_target_arch, current_target_os,
    enforce_resource, flatten_tab_nodes, format_scopes, has_scopes, is_allowed_config_namespace,
    log_warn, parse_scopes, self_exe_path, ActivityHost, ActivitySession, CachedRelease,
    CallerContext, ConfigApplyStatus, ConfigConflict, HostReleaseCaps, ReleaseManifest, Scope,
    TrustedReleaseKeys, ALLOWED_CONFIG_NAMESPACES, MAX_CHUNK_BYTES, RECENT_OFFSET,
};
use side2_crypto::{short_fingerprint, MeshInvite, PeerPinRecord};
use side2_proto::{
    encode, encode_stream_s2f2_frame, valid_utf8, AgentRpc, AgentState, AgentStatusList, BufferId,
    ClientNegotiate, ErrorCode, FleetPeerInfo, FleetPeerState, FleetPeerUpdated,
    Generation, Hello, ImageFetch, ImageUpload, KeepSpec, Label, Message, Packet, PaneKind, Problem,
    PromptV2Answer, RequestId, SessionId, SpaceCreate, SpaceDelete, SpaceId, SpaceSelect,
    SpaceUpdate, SpaceUpdateIfRevision, SplitNode, TabAddShellIfRevision, TabClose,
    TabCloseIfRevision, TabCreate, TabId, TabReorder, TabSelect, TabUpdate, TabUpdateIfRevision,
    TerminalAttach, TerminalBlocksRead, TerminalClearFlags, TerminalClose, TerminalCreate,
    TerminalDetach, TerminalInputBytes, TerminalKeyEvent, TerminalList, TerminalPaste,
    TerminalRename, TerminalResize, TerminalScrollbackRead, TerminalSendSignal,
    TerminalSessionRegister, TranscriptFind, TranscriptTail, TranscriptUnwatch, TranscriptWatch,
    WireBytes, WorkspaceGet, LIFECYCLE_SERVER_REVISION, WIRE_CAP_AGENT_V1,
    WIRE_CAP_LIFECYCLE_EVENTS, WIRE_CAP_PROMPT_V2, WIRE_CAP_TAB_UPDATE_IF_REVISION,
    WIRE_CAP_TRANSCRIPT_PUSH, WIRE_CAP_WORKSPACE_EDITS,
};
use side2_vt::{steady_now_ms, wall_now_ms};

use crate::fleet::FleetAction;
use crate::mesh_server::{
    mesh_client_announce_release, mesh_client_join, mesh_client_ping, mesh_client_pull_config,
    mesh_client_pull_release, MeshConfigPullReply, MeshJoinReply, MeshPingReply,
    MeshReleasePullResult,
};
use crate::server::DaemonServer;
use crate::unix_io::signal_eventfd;
use crate::ws_v2::{
    build_prompt_v2_answer_from_ws, json_err_response, json_ok_response, json_prompt_result_v2,
    json_prompt_v2, json_space, json_tab, json_terminal_frame, json_terminal_summary,
    json_workspace, map_problem_code, parse_signal_field, parse_strict_base64, parse_ws_key,
    parse_ws_mods, serialize_ws_event, PendingRemoteAttach, PendingRemoteTranscript,
    RemoteAttachedTerm,
};

pub(crate) enum PendingFleetRpc {
    WsV2 {
        cfd: RawFd,
        client_id: u64,
        req_id: Value,
        method: String,
        target_host: String,
        caller: CallerContext,
        scope_text: String,
        audit_target: String,
        should_audit: bool,
        watch_peer: bool,
        extra: Option<Value>,
    },
    WsV2TabAddShellFetch {
        cfd: RawFd,
        client_id: u64,
        req_id: Value,
        target_host: String,
        caller: CallerContext,
        scope_text: String,
        should_audit: bool,
        tab_id: TabId,
        pane_name: String,
        req_cwd: String,
        argv: Vec<String>,
        cols: u16,
        rows: u16,
    },
    WsV2TabSelectShellFetch {
        cfd: RawFd,
        client_id: u64,
        req_id: Value,
        target_host: String,
        caller: CallerContext,
        scope_text: String,
        should_audit: bool,
        tab_id: TabId,
        req_sid: Option<u64>,
        req_idx: Option<u32>,
    },
    WsV2TabRenameFetch {
        cfd: RawFd,
        client_id: u64,
        req_id: Value,
        target_host: String,
        caller: CallerContext,
        scope_text: String,
        should_audit: bool,
        tab_id: TabId,
        title: String,
    },
}

pub(crate) enum MeshAsyncOutcome {
    Join {
        reply: MeshJoinReply,
        addr: String,
        scopes: u64,
    },
    Ping(MeshPingReply),
    PublishStaged {
        published: ReleaseManifest,
        binary_path: PathBuf,
    },
    PublishAnnounced {
        payload: Value,
        notified: usize,
    },
    SyncPulled {
        pulled: MeshReleasePullResult,
        addr: String,
        fp: String,
        mode: String,
        channel: String,
        want_apply: bool,
    },
    SyncNoRelease {
        mode: String,
        channel: String,
    },
    SyncSelfChecked {
        pulled: MeshReleasePullResult,
        addr: String,
        fp: String,
        mode: String,
        channel: String,
        want_apply: bool,
        ok: bool,
        err: String,
        report: Value,
    },
    ConfigPulled {
        peer_addr: String,
        peer_fp: String,
        force_resolve: bool,
        bundles: Vec<MeshConfigPullReply>,
    },
}

pub(crate) struct MeshAsyncCall {
    pub cfd: RawFd,
    pub client_id: u64,
    pub req_id: Value,
    pub method: String,
    pub caller: CallerContext,
    pub scope_text: String,
    pub target: String,
    pub cancel: Arc<AtomicBool>,
    pub rx: mpsc::Receiver<Result<MeshAsyncOutcome, Problem>>,
}

pub(crate) fn json_fleet_peer_host(p: &FleetPeerInfo) -> Value {
    let state_str = match p.state {
        FleetPeerState::Disconnected => "disconnected",
        FleetPeerState::Connecting => "connecting",
        FleetPeerState::Connected => "connected",
        FleetPeerState::Reconnecting => "reconnecting",
    };
    json!({
        "id": p.id,
        "label": if p.label.is_empty() { &p.id } else { &p.label },
        "local": false,
        "state": state_str,
        "daemon_id": p.daemon_id.0.to_string(),
        "transport": p.transport,
        "active_target": p.active_target,
        "rtt_ms": p.rtt_ms,
        "error": p.error,
        "ssh": p.ssh,
        "ssh_fallbacks": p.ssh_fallbacks,
        "capabilities": p.capabilities,
        "protocol_version": p.protocol_version,
    })
}

fn json_peer_pin(p: &PeerPinRecord) -> Value {
    json!({
        "peer_id": p.peer_id,
        "label": p.label,
        "fingerprint": p.fingerprint,
        "short_id": short_fingerprint(&p.fingerprint),
        "endpoints": p.endpoints,
        "scopes": format_scopes(p.allowed_scopes),
        "paired_at_ms": p.paired_at_ms,
        "revoked_at_ms": p.revoked_at_ms,
        "active": p.is_active(),
    })
}

fn json_mesh_invite(inv: &MeshInvite, now_ms: u64) -> Value {
    let expired = inv.expires_at_ms > 0 && now_ms >= inv.expires_at_ms;
    json!({
        "invite_id": inv.invite_id,
        "label": inv.label,
        "scopes": format_scopes(inv.scopes),
        "created_at_ms": inv.created_at_ms,
        "expires_at_ms": inv.expires_at_ms,
        "consumed": inv.consumed,
        "consumed_at_ms": inv.consumed_at_ms,
        "consumed_by_fingerprint": inv.consumed_by_fingerprint,
        "active": !inv.consumed && !expired,
    })
}

fn json_cached_release(cr: &CachedRelease) -> Value {
    let canon = canonical_signed_manifest_json(&cr.manifest);
    let mj: Value = serde_json::from_str(&canon).unwrap_or(Value::Null);
    json!({
        "manifest": mj,
        "binary_path": cr.binary_path.to_string_lossy(),
        "manifest_path": cr.manifest_path.to_string_lossy(),
        "total_bytes": cr.total_bytes,
        "mtime_ms": cr.mtime_ms,
    })
}

fn json_config_conflict(c: &ConfigConflict) -> Value {
    json!({
        "ns": c.ns,
        "current_revision": c.current_revision,
        "current_sha256": c.current_sha256,
        "incoming_revision": c.incoming_revision,
        "incoming_sha256": c.incoming_sha256,
        "incoming_parent_sha256": c.incoming_parent_sha256,
        "incoming_publisher": c.incoming_publisher,
        "incoming_key_id": c.incoming_key_id,
        "diff_keys": c.diff_keys,
    })
}

fn url_encode(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for b in s.bytes() {
        if b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.' | b'~') {
            out.push(b as char);
        } else {
            out.push_str(&format!("%{b:02X}"));
        }
    }
    out
}

fn lookup_param<'a>(req: &'a Value, key: &str) -> Option<&'a Value> {
    if let Some(v) = req.get(key) {
        return Some(v);
    }
    if let Some(p) = req.get("payload").and_then(|v| v.as_object()) {
        if let Some(v) = p.get(key) {
            return Some(v);
        }
    }
    if let Some(p) = req.get("params").and_then(|v| v.as_object()) {
        if let Some(v) = p.get(key) {
            return Some(v);
        }
    }
    None
}

fn p_str(req: &Value, key: &str) -> Result<String, Problem> {
    lookup_param(req, key)
        .and_then(|v| v.as_str())
        .map(String::from)
        .ok_or_else(|| Problem::invalid(format!("missing required string field: {key}")))
}

fn p_str_def(req: &Value, key: &str, def: &str) -> String {
    lookup_param(req, key)
        .and_then(|v| v.as_str())
        .map(String::from)
        .unwrap_or_else(|| def.to_string())
}

fn p_bool_def(req: &Value, key: &str, def: bool) -> bool {
    lookup_param(req, key)
        .and_then(|v| v.as_bool())
        .unwrap_or(def)
}

fn p_u64(req: &Value, key: &str) -> Result<u64, Problem> {
    let v = lookup_param(req, key)
        .ok_or_else(|| Problem::invalid(format!("missing required uint64 field: {key}")))?;
    v.as_u64()
        .or_else(|| v.as_str().and_then(|s| s.parse::<u64>().ok()))
        .ok_or_else(|| Problem::invalid(format!("invalid uint64 field: {key}")))
}

fn p_u64_def(req: &Value, key: &str, def: u64) -> u64 {
    lookup_param(req, key)
        .and_then(|v| {
            v.as_u64()
                .or_else(|| v.as_str().and_then(|s| s.parse::<u64>().ok()))
        })
        .unwrap_or(def)
}

fn parse_scopes_param(req: &Value, key: &str, def: u64) -> Result<u64, Problem> {
    let Some(v) = lookup_param(req, key) else {
        return Ok(def);
    };
    if v.is_null() {
        return Ok(def);
    }
    if let Some(s) = v.as_str() {
        return Ok(parse_scopes(s));
    }
    if let Some(arr) = v.as_array() {
        let mut parts = Vec::new();
        for el in arr {
            let s = el
                .as_str()
                .ok_or_else(|| Problem::invalid("scopes array entries must be strings"))?;
            parts.push(s);
        }
        return Ok(parse_scopes(&parts.join(",")));
    }
    Err(Problem::invalid(format!("invalid scopes field: {key}")))
}

fn read_small_text_file(path: &str, max_bytes: usize) -> Result<String, Problem> {
    let f = fs::File::open(path)
        .map_err(|e| Problem::io(format!("open {path}: {e}")))?;
    let mut buf = Vec::new();
    f.take((max_bytes + 1) as u64)
        .read_to_end(&mut buf)
        .map_err(|e| Problem::io(format!("read {path}: {e}")))?;
    if buf.len() > max_bytes {
        return Err(Problem::limit(format!("file exceeds size limit: {path}")));
    }
    String::from_utf8(buf).map_err(|_| Problem::invalid(format!("invalid UTF-8 in {path}")))
}

static REAPED_SELF_CHECKS: OnceLock<Mutex<BTreeMap<libc::pid_t, libc::c_int>>> = OnceLock::new();

fn reaped_map() -> &'static Mutex<BTreeMap<libc::pid_t, libc::c_int>> {
    REAPED_SELF_CHECKS.get_or_init(|| Mutex::new(BTreeMap::new()))
}

pub(crate) fn note_reaped_child(pid: libc::pid_t, status: libc::c_int) {
    if let Ok(mut g) = reaped_map().lock() {
        if g.len() > 64 {
            g.clear();
        }
        g.insert(pid, status);
    }
}

fn take_reaped_child(pid: libc::pid_t) -> Option<libc::c_int> {
    reaped_map().lock().ok().and_then(|mut g| g.remove(&pid))
}

fn run_staged_self_check(
    staged_bin: &Path,
    state_dir: &Path,
    cancel: &AtomicBool,
) -> (bool, Value, String) {
    use std::os::unix::process::CommandExt;

    if cancel.load(Ordering::SeqCst) {
        return (false, json!({}), "mesh operation cancelled".into());
    }
    let mut cmd = Command::new(staged_bin);
    cmd.arg("--self-check");
    if !state_dir.as_os_str().is_empty() {
        cmd.arg("--checkpoint").arg(state_dir);
    }
    cmd.stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    unsafe {
        cmd.pre_exec(|| {
            libc::setpgid(0, 0);
            Ok(())
        });
    }

    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => return (false, json!({}), format!("spawn --self-check failed: {e}")),
    };
    let pid = child.id() as libc::pid_t;
    let deadline = steady_now_ms().saturating_add(15_000);

    let exit_code_opt: Option<i32> = loop {
        if let Some(raw_st) = take_reaped_child(pid) {
            break if libc::WIFEXITED(raw_st) {
                Some(libc::WEXITSTATUS(raw_st))
            } else {
                None
            };
        }
        match child.try_wait() {
            Ok(Some(st)) => break st.code(),
            Ok(None) => {}
            Err(e) => {
                // Main thread SIGCHLD handler may have just reaped `pid`.
                for _ in 0..10 {
                    if let Some(raw_st) = take_reaped_child(pid) {
                        let c = if libc::WIFEXITED(raw_st) {
                            Some(libc::WEXITSTATUS(raw_st))
                        } else {
                            None
                        };
                        let mut stdout_buf = Vec::new();
                        let mut stderr_buf = Vec::new();
                        if let Some(out) = child.stdout.take() {
                            let _ = out.take(64 * 1024).read_to_end(&mut stdout_buf);
                        }
                        if let Some(err) = child.stderr.take() {
                            let _ = err.take(64 * 1024).read_to_end(&mut stderr_buf);
                        }
                        return finalize_self_check(c, &stdout_buf, &stderr_buf);
                    }
                    thread::sleep(std::time::Duration::from_millis(5));
                }
                unsafe {
                    libc::kill(-pid, libc::SIGKILL);
                    libc::kill(pid, libc::SIGKILL);
                }
                let _ = child.wait();
                return (false, json!({}), format!("wait --self-check failed: {e}"));
            }
        }
        if cancel.load(Ordering::SeqCst) {
            unsafe {
                libc::kill(-pid, libc::SIGKILL);
                libc::kill(pid, libc::SIGKILL);
            }
            let _ = child.wait();
            let _ = take_reaped_child(pid);
            return (false, json!({}), "mesh operation cancelled".into());
        }
        if steady_now_ms() >= deadline {
            unsafe {
                libc::kill(-pid, libc::SIGKILL);
                libc::kill(pid, libc::SIGKILL);
            }
            let _ = child.wait();
            let _ = take_reaped_child(pid);
            return (false, json!({}), "self-check timed out".into());
        }
        thread::sleep(std::time::Duration::from_millis(20));
    };

    let mut stdout_buf = Vec::new();
    let mut stderr_buf = Vec::new();
    if let Some(out) = child.stdout.take() {
        let _ = out.take(64 * 1024).read_to_end(&mut stdout_buf);
    }
    if let Some(err) = child.stderr.take() {
        let _ = err.take(64 * 1024).read_to_end(&mut stderr_buf);
    }
    finalize_self_check(exit_code_opt, &stdout_buf, &stderr_buf)
}

fn finalize_self_check(
    exit_code_opt: Option<i32>,
    stdout_buf: &[u8],
    stderr_buf: &[u8],
) -> (bool, Value, String) {
    let stdout_s = String::from_utf8_lossy(stdout_buf).trim().to_string();
    let stderr_s = String::from_utf8_lossy(stderr_buf).trim().to_string();
    let report: Value = serde_json::from_str(&stdout_s).unwrap_or_else(|_| json!({}));
    let ok = exit_code_opt == Some(0) && report.get("ok").and_then(|v| v.as_bool()).unwrap_or(false);
    if ok {
        (true, report, String::new())
    } else {
        let exit_desc = match exit_code_opt {
            Some(c) => format!("exited {c}"),
            None => "terminated by signal".into(),
        };
        let detail = if let Some(errs) = report.get("errors").and_then(|v| v.as_array()) {
            let joined: Vec<&str> = errs.iter().filter_map(|v| v.as_str()).collect();
            if !joined.is_empty() {
                joined.join("; ")
            } else if !stderr_s.is_empty() {
                format!("{exit_desc}: {stderr_s}")
            } else {
                exit_desc
            }
        } else if !stderr_s.is_empty() {
            format!("{exit_desc}: {stderr_s}")
        } else {
            exit_desc
        };
        (false, report, detail)
    }
}

fn spawn_detached_updater_apply(
    staged_bin: &Path,
    sha256: &str,
    release_id: &str,
    release_root: &Path,
    state_dir: &Path,
    ipc_socket: &Path,
) -> Result<(), String> {
    let exe = self_exe_path();
    let mut cmd = Command::new(&exe);
    cmd.arg("updater")
        .arg("apply")
        .arg("--candidate")
        .arg(staged_bin)
        .arg("--sha256")
        .arg(sha256)
        .arg("--release-id")
        .arg(release_id)
        .arg("--release-root")
        .arg(release_root)
        .arg("--state-dir")
        .arg(state_dir)
        .arg("--socket")
        .arg(ipc_socket)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null());
    cmd.spawn().map(|_| ()).map_err(|e| e.to_string())
}

impl DaemonServer {
    pub(crate) fn build_activity_snapshot(&mut self) -> String {
        let mut hosts = vec![ActivityHost {
            label: self.local_host.clone(),
            online: true,
        }];
        let mut sessions = Vec::new();
        let ws = self.store.workspace().clone();
        let active_prompts = self.mcp.prompts_v2().prompts;
        let prompt_sids: BTreeSet<SessionId> = active_prompts.iter().map(|p| p.session_id).collect();
        let sids: Vec<SessionId> = self.terminals.keys().copied().collect();
        for sid in sids {
            let Some(alive) = self.terminals.get(&sid).map(|t| t.summary.alive) else {
                continue;
            };
            let ag = self
                .resolved_status(sid)
                .unwrap_or_else(|| side2_proto::AgentStatusUpdate {
                    session_id: sid,
                    state: AgentState::Unknown,
                    ..Default::default()
                });
            let (project, task) = find_session_project_task(&ws, sid);
            sessions.push(ActivitySession {
                host: self.local_host.clone(),
                project,
                task,
                harness: ag.harness,
                state: ag.state,
                has_prompt: prompt_sids.contains(&sid),
                alive,
            });
        }
        for peer in self.fleet.list_peers() {
            let label = if peer.label.is_empty() {
                peer.id.clone()
            } else {
                peer.label.clone()
            };
            let online = peer.state == FleetPeerState::Connected;
            hosts.push(ActivityHost {
                label: label.clone(),
                online,
            });
            if !online {
                continue;
            }
            let peer_prompt_sids: BTreeSet<SessionId> =
                peer.prompts.iter().map(|p| p.session_id).collect();
            for t in &peer.terminals {
                let ag = peer
                    .agent_statuses
                    .iter()
                    .find(|a| a.session_id == t.session_id);
                let (project, task) = find_session_project_task(&peer.workspace, t.session_id);
                sessions.push(ActivitySession {
                    host: label.clone(),
                    project,
                    task,
                    harness: ag.map(|a| a.harness.clone()).unwrap_or_default(),
                    state: ag.map(|a| a.state).unwrap_or(AgentState::Unknown),
                    has_prompt: peer_prompt_sids.contains(&t.session_id),
                    alive: t.alive,
                });
            }
        }
        side2_core::activity_json(&hosts, &sessions)
    }

    pub(crate) fn drain_fleet_actions(&mut self) {
        let actions = self.fleet.take_actions();
        for act in actions {
            match act {
                FleetAction::PeerUpdated(peer) => {
                    self.emit(Message::FleetPeerUpdated(FleetPeerUpdated { peer }), None);
                }
                FleetAction::ClientSend { cookie, packet } => {
                    if let Some((wfd, cid, peer_id)) = self.ws_peer_cookie_owner.get(&cookie).cloned()
                    {
                        self.handle_ws_peer_packet(wfd, cid, &peer_id, cookie, packet);
                    } else if let Some(cfd) = self.find_ipc_client_by_cookie(cookie) {
                        if let Ok(raw) = encode(&packet) {
                            self.enqueue_to(cfd, std::rc::Rc::new(raw));
                        }
                    }
                }
                FleetAction::ClientClose { cookie } => {
                    if let Some((wfd, cid, peer_id)) = self.ws_peer_cookie_owner.remove(&cookie) {
                        self.handle_ws_peer_closed(wfd, cid, &peer_id, cookie);
                    } else if let Some(cfd) = self.find_ipc_client_by_cookie(cookie) {
                        self.mark_ipc_client_drop(cfd);
                    }
                }
                FleetAction::RpcReply { call_id, reply } => {
                    if let Some(pending) = self.pending_fleet_rpcs.remove(&call_id) {
                        self.finish_fleet_rpc(pending, reply);
                    }
                }
            }
        }
    }

    fn ensure_ws_peer_binding(&mut self, cfd: RawFd, client_id: u64, peer_id: &str) -> Result<u64, Problem> {
        if let Some(pcookie) = self.ws_v2.get_peer_binding_cookie(cfd, peer_id) {
            return Ok(pcookie);
        }
        let pcookie = self.ws_v2.alloc_peer_cookie();
        self.fleet.bind_client(pcookie, peer_id)?;
        self.ws_v2.insert_peer_binding(cfd, peer_id, pcookie);
        self.ws_peer_cookie_owner
            .insert(pcookie, (cfd, client_id, peer_id.to_string()));
        let hello_rid = self.ws_v2.next_peer_req_id(cfd, peer_id);
        let neg_rid = self.ws_v2.next_peer_req_id(cfd, peer_id);
        self.fleet.forward_from_client(
            &self.ep,
            pcookie,
            Packet {
                request_id: RequestId(hello_rid),
                message: Message::Hello(Hello {
                    version: LIFECYCLE_SERVER_REVISION,
                    client_name: "side2-ws-v2".into(),
                }),
            },
        );
        self.fleet.forward_from_client(
            &self.ep,
            pcookie,
            Packet {
                request_id: RequestId(neg_rid),
                message: Message::ClientNegotiate(ClientNegotiate {
                    capabilities: WIRE_CAP_LIFECYCLE_EVENTS
                        | WIRE_CAP_TRANSCRIPT_PUSH
                        | WIRE_CAP_PROMPT_V2,
                    min_frame_interval_ms: 16,
                    max_queued_bytes: 0,
                    resume_event_seq: 0,
                }),
            },
        );
        self.drain_fleet_actions();
        if self.ws_v2.get_peer_binding_cookie(cfd, peer_id).is_none() {
            return Err(Problem::io("peer disconnected during bind"));
        }
        Ok(pcookie)
    }

    fn handle_ws_peer_closed(&mut self, cfd: RawFd, client_id: u64, peer_id: &str, peer_cookie: u64) {
        let (pending, pending_tr) = self
            .ws_v2
            .remove_peer_binding(cfd, client_id, peer_id, peer_cookie);
        for p in pending {
            self.ws_v2.send_client_json_if_id(
                &self.ep,
                cfd,
                client_id,
                &json_err_response(&p.req_id, "io", "peer disconnected during attach"),
            );
        }
        for r in pending_tr {
            self.ws_v2.send_client_json_if_id(
                &self.ep,
                cfd,
                client_id,
                &json_err_response(&r.req_id, "io", "peer disconnected during transcript subscription"),
            );
        }
    }

    fn handle_ws_peer_packet(
        &mut self,
        cfd: RawFd,
        client_id: u64,
        peer_id: &str,
        peer_cookie: u64,
        pkt: Packet,
    ) {
        if !self.ws_v2.client_matches_id(cfd, client_id) {
            return;
        }
        let req_id_num = pkt.request_id.0;
        if req_id_num != 0 {
            if let Some(requests) = self
                .ws_v2
                .take_pending_remote_transcript(cfd, peer_id, req_id_num)
            {
                for mut r in requests {
                    if self.ws_v2.get_peer_binding_cookie(cfd, peer_id) != Some(peer_cookie) {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&r.req_id, "io", "peer disconnected during subscribe"),
                        );
                        continue;
                    }
                    if r.path.is_empty() {
                        match &pkt.message {
                            Message::TranscriptPath(tp) if !tp.path.is_empty() => {
                                r.path = tp.path.clone();
                                r.harness = if tp.harness.is_empty() {
                                    "claude".into()
                                } else {
                                    tp.harness.clone()
                                };
                                if self
                                    .ws_v2
                                    .has_remote_transcript_watch(client_id, peer_id, &r.path)
                                {
                                    match self.ws_v2.install_remote_transcript_sub(
                                        client_id,
                                        peer_id,
                                        r.sid,
                                        r.harness.clone(),
                                        r.path.clone(),
                                        None,
                                        r.from_epoch,
                                        r.from_cursor,
                                        r.limit,
                                    ) {
                                        Ok((payload, unwatch_prev)) => {
                                            if let Some(prev) = unwatch_prev {
                                                let rid = self.ws_v2.next_peer_req_id(cfd, peer_id);
                                                self.fleet.forward_from_client(
                                                    &self.ep,
                                                    peer_cookie,
                                                    Packet {
                                                        request_id: RequestId(rid),
                                                        message: Message::TranscriptUnwatch(
                                                            TranscriptUnwatch { path: prev },
                                                        ),
                                                    },
                                                );
                                                self.drain_fleet_actions();
                                            }
                                            self.ws_v2.send_client_json_if_id(
                                                &self.ep,
                                                cfd,
                                                client_id,
                                                &json_ok_response(&r.req_id, payload),
                                            );
                                        }
                                        Err(e) => {
                                            self.ws_v2.send_client_json_if_id(
                                                &self.ep,
                                                cfd,
                                                client_id,
                                                &json_err_response(
                                                    &r.req_id,
                                                    map_problem_code(&e),
                                                    &e.message,
                                                ),
                                            );
                                        }
                                    }
                                    continue;
                                }
                                let path_clone = r.path.clone();
                                if self.ws_v2.enqueue_waiting_remote_transcript_path(
                                    cfd,
                                    peer_id,
                                    &path_clone,
                                    r.clone(),
                                ) {
                                    continue;
                                }
                                let rid = self.ws_v2.next_peer_req_id(cfd, peer_id);
                                self.ws_v2.add_pending_remote_transcript(cfd, peer_id, rid, r);
                                self.fleet.forward_from_client(
                                    &self.ep,
                                    peer_cookie,
                                    Packet {
                                        request_id: RequestId(rid),
                                        message: Message::TranscriptWatch(TranscriptWatch {
                                            path: path_clone,
                                            offset: RECENT_OFFSET,
                                            max_bytes: MAX_CHUNK_BYTES,
                                        }),
                                    },
                                );
                                self.drain_fleet_actions();
                            }
                            _ => {
                                self.ws_v2.send_client_json_if_id(
                                    &self.ep,
                                    cfd,
                                    client_id,
                                    &json_err_response(
                                        &r.req_id,
                                        "not_found",
                                        "no transcript found for peer session",
                                    ),
                                );
                            }
                        }
                    } else {
                        match &pkt.message {
                            Message::TranscriptUpdate(upd) if upd.path == r.path => {
                                match self.ws_v2.install_remote_transcript_sub(
                                    client_id,
                                    peer_id,
                                    r.sid,
                                    r.harness.clone(),
                                    r.path.clone(),
                                    Some(upd),
                                    r.from_epoch,
                                    r.from_cursor,
                                    r.limit,
                                ) {
                                    Ok((payload, unwatch_prev)) => {
                                        if let Some(prev) = unwatch_prev {
                                            let rid = self.ws_v2.next_peer_req_id(cfd, peer_id);
                                            self.fleet.forward_from_client(
                                                &self.ep,
                                                peer_cookie,
                                                Packet {
                                                    request_id: RequestId(rid),
                                                    message: Message::TranscriptUnwatch(
                                                        TranscriptUnwatch { path: prev },
                                                    ),
                                                },
                                            );
                                            self.drain_fleet_actions();
                                        }
                                        self.ws_v2.send_client_json_if_id(
                                            &self.ep,
                                            cfd,
                                            client_id,
                                            &json_ok_response(&r.req_id, payload),
                                        );
                                    }
                                    Err(e) => {
                                        self.ws_v2.send_client_json_if_id(
                                            &self.ep,
                                            cfd,
                                            client_id,
                                            &json_err_response(
                                                &r.req_id,
                                                map_problem_code(&e),
                                                &e.message,
                                            ),
                                        );
                                    }
                                }
                            }
                            _ => {
                                self.ws_v2.send_client_json_if_id(
                                    &self.ep,
                                    cfd,
                                    client_id,
                                    &json_err_response(
                                        &r.req_id,
                                        "io",
                                        "remote transcript watch failed",
                                    ),
                                );
                                if !self
                                    .ws_v2
                                    .has_remote_transcript_watch(client_id, peer_id, &r.path)
                                {
                                    let rid = self.ws_v2.next_peer_req_id(cfd, peer_id);
                                    self.fleet.forward_from_client(
                                        &self.ep,
                                        peer_cookie,
                                        Packet {
                                            request_id: RequestId(rid),
                                            message: Message::TranscriptUnwatch(
                                                TranscriptUnwatch { path: r.path },
                                            ),
                                        },
                                    );
                                    self.drain_fleet_actions();
                                }
                            }
                        }
                    }
                }
                return;
            }
        }
        if req_id_num == 0 {
            if let Message::TranscriptUpdate(upd) = &pkt.message {
                self.ws_v2
                    .on_remote_transcript_update(&self.ep, cfd, client_id, peer_id, upd);
                return;
            }
        }
        match pkt.message {
            Message::TerminalFrame(frame) => {
                if req_id_num != 0 {
                    if let Some((pending, attached)) = self
                        .ws_v2
                        .take_pending_remote_attach(cfd, peer_id, req_id_num)
                    {
                        if frame.session_id == pending.sid {
                            self.ws_v2.send_client_json_if_id(
                                &self.ep,
                                cfd,
                                client_id,
                                &json_ok_response(
                                    &pending.req_id,
                                    json!({
                                        "session_id": pending.sid.0.to_string(),
                                        "host": peer_id,
                                        "attached": true,
                                        "cols": frame.cols,
                                        "rows": frame.rows,
                                        "generation": frame.generation.0.to_string(),
                                        "binary_frames": attached.binary_frames,
                                    }),
                                ),
                            );
                            self.send_remote_frame_to_ws(cfd, client_id, peer_id, &attached, &frame);
                        } else {
                            self.ws_v2.send_client_json_if_id(
                                &self.ep,
                                cfd,
                                client_id,
                                &json_err_response(&pending.req_id, "io", "mismatched attach snapshot"),
                            );
                        }
                        return;
                    }
                }
                if let Some(att) = self.ws_v2.get_remote_attached(cfd, peer_id, frame.session_id) {
                    if att.snapshot_request == 0 {
                        self.send_remote_frame_to_ws(cfd, client_id, peer_id, &att, &frame);
                    }
                }
            }
            Message::ErrorResponse(err) if req_id_num != 0 => {
                if let Some((pending, _)) =
                    self.ws_v2.take_pending_remote_attach(cfd, peer_id, req_id_num)
                {
                    let code = map_problem_code(&Problem::new(err.code, err.message.clone()));
                    self.ws_v2.send_client_json_if_id(
                        &self.ep,
                        cfd,
                        client_id,
                        &json_err_response(&pending.req_id, code, &err.message),
                    );
                }
            }
            Message::WorkspaceStateUpdated(_)
            | Message::TerminalStatusUpdate(_)
            | Message::TerminalExited(_)
            | Message::TerminalLifecycleEvent(_)
            | Message::AgentStatusUpdate(_)
            | Message::PromptV2Opened(_)
            | Message::PromptV2Result(_) => {
                let _ = peer_cookie;
                if self
                    .ws_v2
                    .client_may_see_peer_event(cfd, client_id, &pkt.message, peer_id)
                {
                    if let Some(ev) =
                        serialize_ws_event(&pkt.message, 0, self.ws_v2.epoch, peer_id)
                    {
                        self.ws_v2
                            .send_client_json_if_id(&self.ep, cfd, client_id, &ev);
                    }
                }
            }
            _ => {}
        }
    }

    fn send_remote_frame_to_ws(
        &mut self,
        cfd: RawFd,
        client_id: u64,
        peer_id: &str,
        att: &RemoteAttachedTerm,
        frame: &side2_proto::TerminalFrame,
    ) {
        if att.binary_frames {
            let bytes = encode_stream_s2f2_frame(frame, att.stream_id);
            self.ws_v2
                .send_client_binary_if_id(&self.ep, cfd, client_id, &bytes);
        } else {
            let ev = json!({
                "type": "event",
                "event": "terminal.frame",
                "host": peer_id,
                "payload": json_terminal_frame(frame),
            });
            self.ws_v2.send_client_json_if_id(&self.ep, cfd, client_id, &ev);
        }
    }

    fn finish_fleet_rpc(&mut self, pending: PendingFleetRpc, reply: Result<Packet, Problem>) {
        match pending {
            PendingFleetRpc::WsV2 {
                cfd,
                client_id,
                req_id,
                method,
                target_host,
                caller,
                scope_text,
                audit_target,
                should_audit,
                watch_peer,
                extra,
            } => {
                if !self.ws_v2.client_matches_id(cfd, client_id) {
                    return;
                }
                let pkt = match reply {
                    Ok(p) => p,
                    Err(e) => {
                        let code = if method.starts_with("agent.") {
                            if e.code == ErrorCode::Version {
                                "unsupported"
                            } else {
                                "peer_unavailable"
                            }
                        } else {
                            map_problem_code(&e)
                        };
                        if should_audit {
                            self.audit_ws(&caller, &target_host, &method, &scope_text, &audit_target, "allow", code);
                        }
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, code, &e.message),
                        );
                        return;
                    }
                };
                if let Message::ErrorResponse(e) = pkt.message {
                    let prob = Problem::new(e.code, e.message.clone());
                    let code = map_problem_code(&prob);
                    if should_audit {
                        self.audit_ws(&caller, &target_host, &method, &scope_text, &audit_target, "allow", code);
                    }
                    self.ws_v2.send_client_json_if_id(
                        &self.ep,
                        cfd,
                        client_id,
                        &json_err_response(&req_id, code, &e.message),
                    );
                    return;
                }

                // Special case: agent.v1 remote AgentRpcResult
                if let Message::AgentRpcResult(res) = pkt.message {
                    if !res.error.is_empty() {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, &res.error, &res.error),
                        );
                    } else {
                        let payload: Value =
                            serde_json::from_str(&res.payload).unwrap_or_else(|_| json!({}));
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_ok_response(&req_id, payload),
                        );
                    }
                    return;
                }

                let converted: Result<Value, Problem> = (|| match (method.as_str(), pkt.message) {
                    ("workspace.get", Message::WorkspaceState(ws)) => {
                        let mut v = json_workspace(&crate::ws_v2::filter_workspace_for_caller(&ws, &caller));
                        v["host"] = json!(target_host);
                        Ok(v)
                    }
                    ("space.create" | "space.update" | "space.rename", Message::SpaceState(sp)) => {
                        let mut v = json_space(&sp);
                        v["host"] = json!(target_host);
                        Ok(v)
                    }
                    ("space.delete" | "tab.close" | "terminal.input" | "terminal.key" | "terminal.paste" | "terminal.resize" | "terminal.close" | "terminal.signal" | "terminal.clear_flags" | "terminal.rename" | "terminal.register_session", Message::Ack(_)) => {
                        Ok(extra.unwrap_or_else(|| json!({"ok": true, "host": target_host})))
                    }
                    ("space.select", Message::WorkspaceState(_) | Message::Ack(_)) => {
                        Ok(extra.unwrap_or_else(|| json!({"ok": true, "host": target_host})))
                    }
                    ("tab.select" | "tab.reorder", Message::SpaceState(_) | Message::Ack(_)) => {
                        Ok(extra.unwrap_or_else(|| json!({"ok": true, "host": target_host})))
                    }
                    ("tab.create" | "tab.update" | "tab.rename", Message::TabState(tab)) => {
                        let mut v = json_tab(&tab);
                        v["host"] = json!(target_host);
                        Ok(v)
                    }
                    ("tab.add_shell", Message::TabState(tab)) => {
                        let active = (tab.active_leaf as usize)
                            .min(tab.nodes.len().saturating_sub(1));
                        let sid = tab.nodes.get(active).map(|n| n.session_id.0).unwrap_or(0);
                        let pane_name = extra
                            .as_ref()
                            .and_then(|v| v.get("pane_name"))
                            .and_then(|v| v.as_str())
                            .map(String::from)
                            .or_else(|| tab.nodes.get(active).map(|n| n.pane_name.clone()))
                            .unwrap_or_default();
                        Ok(json!({
                            "host": target_host,
                            "tab_id": tab.tab_id.0.to_string(),
                            "session_id": sid.to_string(),
                            "pane_name": pane_name,
                            "leaf_index": active,
                            "active_leaf": tab.active_leaf,
                            "active_shell_index": tab.active_leaf,
                            "tab": json_tab(&tab),
                        }))
                    }
                    ("tab.select_shell", Message::TabState(tab)) => {
                        let sel_sid = extra
                            .as_ref()
                            .and_then(|v| v.get("session_id"))
                            .cloned()
                            .unwrap_or(Value::Null);
                        Ok(json!({
                            "host": target_host,
                            "tab_id": tab.tab_id.0.to_string(),
                            "active_leaf": tab.active_leaf,
                            "active_shell_index": tab.active_leaf,
                            "session_id": sel_sid,
                        }))
                    }
                    ("agent.list", Message::AgentStatusListing(list)) => {
                        let agents: Vec<Value> = list
                            .items
                            .iter()
                            .filter(|a| allows_session(&caller, a.session_id.0, None))
                            .map(|a| {
                                json!({
                                    "host": target_host,
                                    "session_id": a.session_id.0.to_string(),
                                    "agent_state": crate::ws_v2::agent_state_str(a.state),
                                    "source": a.source.strip_suffix("+question").unwrap_or(&a.source),
                                    "question_pending": side2_vt::question_pending(a),
                                    "detail": a.detail,
                                    "harness": a.harness,
                                    "external_session_id": a.external_session_id,
                                    "seq": a.seq.to_string(),
                                })
                            })
                            .collect();
                        Ok(json!({"host": target_host, "agents": agents}))
                    }
                    ("terminal.list", Message::TerminalListing(tl)) => {
                        let mut arr = Vec::new();
                        let mut rows: std::collections::BTreeMap<SessionId, usize> =
                            std::collections::BTreeMap::new();
                        for s in &tl.terminals {
                            if !allows_session(&caller, s.session_id.0, None) {
                                continue;
                            }
                            rows.insert(s.session_id, arr.len());
                            let mut entry = json_terminal_summary(s);
                            entry["host"] = json!(target_host);
                            arr.push(entry);
                        }
                        if let Some(peer) = self.fleet.peer_info(&target_host) {
                            if peer.state == FleetPeerState::Connected {
                                for a in &peer.agent_statuses {
                                    if let Some(&idx) = rows.get(&a.session_id) {
                                        if let Some(obj) = arr[idx].as_object_mut() {
                                            obj.insert("agent_state".into(), json!(format!("{:?}", a.state).to_ascii_lowercase()));
                                            obj.insert("question_pending".into(), json!(side2_vt::question_pending(a)));
                                            obj.insert("source".into(), json!(a.source));
                                            obj.insert("agent_source".into(), json!(a.source));
                                            obj.insert("detail".into(), json!(a.detail));
                                            obj.insert("agent_detail".into(), json!(a.detail));
                                            obj.insert("harness".into(), json!(a.harness));
                                            obj.insert("agent_harness".into(), json!(a.harness));
                                            obj.insert("external_session_id".into(), json!(a.external_session_id));
                                            obj.insert("agent_external_session_id".into(), json!(a.external_session_id));
                                            obj.insert("agent_seq".into(), json!(a.seq.to_string()));
                                        }
                                    }
                                }
                                if watch_peer {
                                    for st in &peer.statuses {
                                        if let Some(&idx) = rows.get(&st.session_id) {
                                            arr[idx]["attention"] = json!(st.attention);
                                            arr[idx]["unread"] = json!(st.unread);
                                        }
                                    }
                                }
                            }
                        }
                        Ok(json!({"host": target_host, "terminals": arr}))
                    }
                    ("terminal.create", Message::TerminalCreated(cr)) => Ok(json!({
                        "host": target_host,
                        "session_id": cr.session_id.0.to_string(),
                        "cols": cr.frame.cols,
                        "rows": cr.frame.rows,
                        "generation": cr.frame.generation.0.to_string(),
                        "alive": true,
                        "exit_status": -1,
                    })),
                    ("terminal.scrollback", Message::ScrollbackRows(sb)) => {
                        let start_row = extra
                            .as_ref()
                            .and_then(|v| v.as_u64())
                            .unwrap_or(0) as u32;
                        let rows: Vec<Value> = sb
                            .rows
                            .iter()
                            .map(|r| {
                                let mut s = String::new();
                                for c in &r.cells {
                                    if c.wide == 2 {
                                        continue;
                                    }
                                    if c.grapheme.is_empty() {
                                        s.push(' ');
                                    } else {
                                        for &cp in &c.grapheme {
                                            if let Some(ch) = char::from_u32(cp) {
                                                s.push(ch);
                                            }
                                        }
                                    }
                                }
                                json!({
                                    "y": r.y,
                                    "text": s.trim_end_matches(' '),
                                })
                            })
                            .collect();
                        Ok(json!({
                            "host": target_host,
                            "session_id": sb.session_id.0.to_string(),
                            "start_row": start_row,
                            "total": sb.total.to_string(),
                            "rows": rows,
                        }))
                    }
                    ("terminal.blocks", Message::TerminalBlocks(tb)) => {
                        let blocks: Vec<Value> = tb
                            .blocks
                            .iter()
                            .map(|b| {
                                json!({
                                    "start_gen": b.start_gen.0.to_string(),
                                    "end_gen": b.end_gen.0.to_string(),
                                    "has_exit_code": b.has_exit_code,
                                    "exit_code": b.exit_code,
                                    "complete": b.complete,
                                    "command_row_hint": b.command_row_hint,
                                })
                            })
                            .collect();
                        Ok(json!({
                            "host": target_host,
                            "session_id": tb.session_id.0.to_string(),
                            "cwd": tb.cwd,
                            "blocks": blocks,
                        }))
                    }
                    ("prompt.list", Message::PromptV2Listing(list)) => {
                        let prompts: Vec<Value> = list
                            .prompts
                            .iter()
                            .filter(|p| allows_session(&caller, p.session_id.0, None))
                            .map(|p| {
                                let mut v = json_prompt_v2(p);
                                v["host"] = json!(target_host);
                                v
                            })
                            .collect();
                        Ok(json!({"host": target_host, "prompts": prompts}))
                    }
                    ("prompt.answer", Message::PromptV2Result(res)) => {
                        Ok(json_prompt_result_v2(&res))
                    }
                    ("image.upload", Message::ImageUploaded(up)) => Ok(json!({
                        "host": target_host,
                        "session_id": up.session_id.0.to_string(),
                        "mime_type": "image/png",
                        "path": up.path,
                        "size_bytes": up.size_bytes,
                    })),
                    ("image.fetch", Message::ImageData(data)) => Ok(json!({
                        "host": target_host,
                        "path": data.path,
                        "mime_type": data.mime_type,
                        "data_base64": base64::engine::general_purpose::STANDARD.encode(&data.bytes.0),
                        "mtime_ms": data.mtime_ms.to_string(),
                    })),
                    ("transcript.find", Message::TranscriptPath(tp)) => Ok(json!({
                        "host": target_host,
                        "path": tp.path,
                        "harness": tp.harness,
                        "external_session_id": tp.external_session_id,
                    })),
                    ("transcript.tail", Message::TranscriptChunk(tc)) => Ok(json!({
                        "host": target_host,
                        "data": String::from_utf8_lossy(&tc.data.0),
                        "next_offset": tc.next_offset,
                        "file_size": tc.file_size,
                        "truncated": tc.truncated,
                    })),
                    _ => Err(Problem::io(format!("unexpected remote reply for {method}"))),
                })();

                match converted {
                    Ok(payload) => {
                        if should_audit {
                            self.audit_ws(&caller, &target_host, &method, &scope_text, &audit_target, "allow", "ok");
                        }
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_ok_response(&req_id, payload),
                        );
                    }
                    Err(e) => {
                        let code = map_problem_code(&e);
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, code, &e.message),
                        );
                    }
                }
            }
            PendingFleetRpc::WsV2TabAddShellFetch {
                cfd,
                client_id,
                req_id,
                target_host,
                caller,
                scope_text,
                should_audit,
                tab_id,
                pane_name,
                req_cwd,
                argv,
                cols,
                rows,
            } => {
                if !self.ws_v2.client_matches_id(cfd, client_id) {
                    return;
                }
                let audit_target = format!("tab:{}", tab_id.0);
                let ws = match reply {
                    Ok(Packet { message: Message::WorkspaceState(ws), .. }) => ws,
                    Ok(Packet { message: Message::ErrorResponse(e), .. }) => {
                        let prob = Problem::new(e.code, e.message.clone());
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, map_problem_code(&prob), &e.message),
                        );
                        return;
                    }
                    Ok(_) => {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, "io", "unexpected reply for workspace.get"),
                        );
                        return;
                    }
                    Err(e) => {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, map_problem_code(&e), &e.message),
                        );
                        return;
                    }
                };
                let existing = ws.tabs.iter().find(|t| t.tab_id == tab_id).cloned();
                let Some(mut flat) = existing else {
                    if !caller.allowed_space_ids.is_empty() {
                        self.audit_ws(&caller, &target_host, "tab.add_shell", &scope_text, &audit_target, "deny", "permission_denied");
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, "permission_denied", "permission_denied: tab not permitted"),
                        );
                    } else {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, "not_found", "unknown tab"),
                        );
                    }
                    return;
                };
                if let Err(e) = enforce_resource(&caller, &target_host, Some(flat.space_id.0), None) {
                    self.audit_ws(&caller, &target_host, "tab.add_shell", &scope_text, &audit_target, "deny", "permission_denied");
                    self.ws_v2.send_client_json_if_id(
                        &self.ep,
                        cfd,
                        client_id,
                        &json_err_response(&req_id, "permission_denied", &e.message),
                    );
                    return;
                }
                flatten_tab_nodes(&mut flat);
                if flat.nodes.len() >= 64 {
                    self.ws_v2.send_client_json_if_id(
                        &self.ep,
                        cfd,
                        client_id,
                        &json_err_response(&req_id, "limit", "tab shell limit reached"),
                    );
                    return;
                }
                let cwd = if !req_cwd.is_empty() {
                    req_cwd
                } else {
                    ws.spaces
                        .iter()
                        .find(|s| s.space_id == flat.space_id && !s.cwd.is_empty())
                        .map(|s| s.cwd.clone())
                        .or_else(|| std::env::var("HOME").ok().filter(|s| !s.is_empty()))
                        .unwrap_or_else(|| "/".into())
                };
                let msg = Message::TabAddShellIfRevision(TabAddShellIfRevision {
                    workspace_rev: ws.workspace_rev,
                    tab_id,
                    cols,
                    rows,
                    pane_name: pane_name.clone(),
                    keep: KeepSpec {
                        enabled: argv.is_empty(),
                        template_name: if argv.is_empty() {
                            "shell".into()
                        } else {
                            String::new()
                        },
                        cwd,
                        argv,
                        harness: String::new(),
                        external_session_id: String::new(),
                    },
                });
                match self.fleet.call_peer(&self.ep, &target_host, msg, 15_000) {
                    Ok(call_id) => {
                        self.pending_fleet_rpcs.insert(
                            call_id,
                            PendingFleetRpc::WsV2 {
                                cfd,
                                client_id,
                                req_id,
                                method: "tab.add_shell".into(),
                                target_host,
                                caller,
                                scope_text,
                                audit_target,
                                should_audit,
                                watch_peer: false,
                                extra: Some(json!({"pane_name": pane_name})),
                            },
                        );
                        self.drain_fleet_actions();
                    }
                    Err(e) => {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, map_problem_code(&e), &e.message),
                        );
                    }
                }
            }
            PendingFleetRpc::WsV2TabSelectShellFetch {
                cfd,
                client_id,
                req_id,
                target_host,
                caller,
                scope_text,
                should_audit,
                tab_id,
                req_sid,
                req_idx,
            } => {
                if !self.ws_v2.client_matches_id(cfd, client_id) {
                    return;
                }
                let audit_target = format!("tab:{}", tab_id.0);
                let ws = match reply {
                    Ok(Packet { message: Message::WorkspaceState(ws), .. }) => ws,
                    Ok(Packet { message: Message::ErrorResponse(e), .. }) => {
                        let prob = Problem::new(e.code, e.message.clone());
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, map_problem_code(&prob), &e.message),
                        );
                        return;
                    }
                    Ok(_) => {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, "io", "unexpected reply for workspace.get"),
                        );
                        return;
                    }
                    Err(e) => {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, map_problem_code(&e), &e.message),
                        );
                        return;
                    }
                };
                let existing = ws.tabs.iter().find(|t| t.tab_id == tab_id).cloned();
                let Some(mut flat) = existing else {
                    if !caller.allowed_space_ids.is_empty() {
                        self.audit_ws(&caller, &target_host, "tab.select_shell", &scope_text, &audit_target, "deny", "permission_denied");
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, "permission_denied", "permission_denied: tab not permitted"),
                        );
                    } else {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, "not_found", "unknown tab"),
                        );
                    }
                    return;
                };
                flatten_tab_nodes(&mut flat);
                let target_idx = if let Some(sid) = req_sid {
                    let Some(pos) = flat
                        .nodes
                        .iter()
                        .position(|n| n.kind == PaneKind::Terminal && n.session_id.0 == sid)
                    else {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, "not_found", "session not in tab"),
                        );
                        return;
                    };
                    pos as u32
                } else {
                    let idx = req_idx.unwrap_or(u32::MAX);
                    if (idx as usize) >= flat.nodes.len() {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, "invalid", "shell index out of range"),
                        );
                        return;
                    }
                    idx
                };
                let sel_sid = flat.nodes.get(target_idx as usize).and_then(|n| {
                    if n.kind == PaneKind::Terminal && n.session_id.0 != 0 {
                        Some(n.session_id.0)
                    } else {
                        None
                    }
                });
                if let Err(e) = enforce_resource(&caller, &target_host, Some(flat.space_id.0), sel_sid) {
                    self.audit_ws(&caller, &target_host, "tab.select_shell", &scope_text, &audit_target, "deny", "permission_denied");
                    self.ws_v2.send_client_json_if_id(
                        &self.ep,
                        cfd,
                        client_id,
                        &json_err_response(&req_id, "permission_denied", &e.message),
                    );
                    return;
                }
                let upd = TabUpdate {
                    tab_id: flat.tab_id,
                    title: flat.title,
                    pinned: flat.pinned,
                    active_leaf: target_idx,
                    nodes: flat.nodes,
                    labels: flat.labels,
                    meta_json: flat.meta_json,
                };
                let has_rev_cap = self
                    .fleet
                    .peer_info(&target_host)
                    .is_some_and(|p| (p.capabilities & WIRE_CAP_TAB_UPDATE_IF_REVISION) != 0);
                let msg = if has_rev_cap {
                    Message::TabUpdateIfRevision(TabUpdateIfRevision {
                        workspace_rev: ws.workspace_rev,
                        update: upd,
                    })
                } else {
                    Message::TabUpdate(upd)
                };
                match self.fleet.call_peer(&self.ep, &target_host, msg, 15_000) {
                    Ok(call_id) => {
                        self.pending_fleet_rpcs.insert(
                            call_id,
                            PendingFleetRpc::WsV2 {
                                cfd,
                                client_id,
                                req_id,
                                method: "tab.select_shell".into(),
                                target_host,
                                caller,
                                scope_text,
                                audit_target,
                                should_audit,
                                watch_peer: false,
                                extra: Some(json!({
                                    "session_id": sel_sid.map(|v| json!(v.to_string())).unwrap_or(Value::Null)
                                })),
                            },
                        );
                        self.drain_fleet_actions();
                    }
                    Err(e) => {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, map_problem_code(&e), &e.message),
                        );
                    }
                }
            }
            PendingFleetRpc::WsV2TabRenameFetch {
                cfd,
                client_id,
                req_id,
                target_host,
                caller,
                scope_text,
                should_audit,
                tab_id,
                title,
            } => {
                if !self.ws_v2.client_matches_id(cfd, client_id) {
                    return;
                }
                let audit_target = format!("tab:{}", tab_id.0);
                let ws = match reply {
                    Ok(Packet { message: Message::WorkspaceState(ws), .. }) => ws,
                    Ok(Packet { message: Message::ErrorResponse(e), .. }) => {
                        let prob = Problem::new(e.code, e.message.clone());
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, map_problem_code(&prob), &e.message),
                        );
                        return;
                    }
                    Ok(_) => {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, "io", "unexpected reply for workspace.get"),
                        );
                        return;
                    }
                    Err(e) => {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, map_problem_code(&e), &e.message),
                        );
                        return;
                    }
                };
                let existing = ws.tabs.iter().find(|t| t.tab_id == tab_id).cloned();
                let Some(existing) = existing else {
                    if !caller.allowed_space_ids.is_empty() {
                        self.audit_ws(&caller, &target_host, "tab.rename", &scope_text, &audit_target, "deny", "permission_denied");
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, "permission_denied", "permission_denied: tab not permitted"),
                        );
                    } else {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, "not_found", "unknown tab"),
                        );
                    }
                    return;
                };
                if let Err(e) = enforce_resource(&caller, &target_host, Some(existing.space_id.0), None) {
                    self.audit_ws(&caller, &target_host, "tab.rename", &scope_text, &audit_target, "deny", "permission_denied");
                    self.ws_v2.send_client_json_if_id(
                        &self.ep,
                        cfd,
                        client_id,
                        &json_err_response(&req_id, "permission_denied", &e.message),
                    );
                    return;
                }
                let upd = TabUpdate {
                    tab_id: existing.tab_id,
                    title,
                    pinned: existing.pinned,
                    active_leaf: existing.active_leaf,
                    nodes: existing.nodes,
                    labels: existing.labels,
                    meta_json: existing.meta_json,
                };
                let has_rev_cap = self
                    .fleet
                    .peer_info(&target_host)
                    .is_some_and(|p| (p.capabilities & WIRE_CAP_TAB_UPDATE_IF_REVISION) != 0);
                let msg = if has_rev_cap {
                    Message::TabUpdateIfRevision(TabUpdateIfRevision {
                        workspace_rev: ws.workspace_rev,
                        update: upd,
                    })
                } else {
                    Message::TabUpdate(upd)
                };
                match self.fleet.call_peer(&self.ep, &target_host, msg, 15_000) {
                    Ok(call_id) => {
                        self.pending_fleet_rpcs.insert(
                            call_id,
                            PendingFleetRpc::WsV2 {
                                cfd,
                                client_id,
                                req_id,
                                method: "tab.rename".into(),
                                target_host,
                                caller,
                                scope_text,
                                audit_target,
                                should_audit,
                                watch_peer: false,
                                extra: None,
                            },
                        );
                        self.drain_fleet_actions();
                    }
                    Err(e) => {
                        self.ws_v2.send_client_json_if_id(
                            &self.ep,
                            cfd,
                            client_id,
                            &json_err_response(&req_id, map_problem_code(&e), &e.message),
                        );
                    }
                }
            }
        }
    }

    pub(crate) fn dispatch_remote_agent_v1_ws(
        &mut self,
        cfd: RawFd,
        client_id: u64,
        req_id: &Value,
        req: &Value,
        target_host: &str,
        caller: &CallerContext,
        scope_text: &str,
        subject: String,
    ) {
        let rpc = AgentRpc {
            subject,
            host: target_host.to_string(),
            scopes: caller.scopes,
            expires_at_ms: caller.expires_at_ms,
            spaces: caller.allowed_space_ids.iter().copied().collect(),
            sessions: caller.allowed_session_ids.iter().copied().collect(),
            request: req.to_string(),
        };
        let method = req
            .get("type")
            .and_then(|v| v.as_str())
            .unwrap_or("agent")
            .to_string();
        match self
            .fleet
            .call_peer(&self.ep, target_host, Message::AgentRpc(rpc), 15_000)
        {
            Ok(call_id) => {
                self.pending_fleet_rpcs.insert(
                    call_id,
                    PendingFleetRpc::WsV2 {
                        cfd,
                        client_id,
                        req_id: req_id.clone(),
                        method,
                        target_host: target_host.to_string(),
                        caller: caller.clone(),
                        scope_text: scope_text.to_string(),
                        audit_target: "agent".into(),
                        should_audit: false,
                        watch_peer: false,
                        extra: None,
                    },
                );
                self.drain_fleet_actions();
            }
            Err(e) => {
                let code = if e.code == ErrorCode::Version || e.code == ErrorCode::Missing {
                    "unsupported"
                } else {
                    "peer_unavailable"
                };
                self.ws_v2.send_client_json(
                    &self.ep,
                    cfd,
                    &json_err_response(req_id, code, code),
                );
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn dispatch_remote_ws_v2(
        &mut self,
        cfd: RawFd,
        client_id: u64,
        req_id: &Value,
        method: &str,
        req: &Value,
        target_host: &str,
        caller: &CallerContext,
        scope_text: &str,
        should_audit: bool,
    ) {
        if let Err(e) = enforce_resource(caller, target_host, None, None) {
            self.audit_ws(
                caller,
                target_host,
                method,
                scope_text,
                method,
                "deny",
                "permission_denied",
            );
            self.ws_v2.send_client_json(
                &self.ep,
                cfd,
                &json_err_response(req_id, "permission_denied", &e.message),
            );
            return;
        }
        if self.fleet.peer_info(target_host).is_none() {
            self.ws_v2.send_client_json(
                &self.ep,
                cfd,
                &json_err_response(req_id, "not_found", "unknown fleet peer"),
            );
            return;
        }

        // Handle streaming terminal.attach & terminal.detach via PeerBinding.
        if method == "terminal.attach" {
            let res: Result<(), Problem> = (|| {
                let sid = SessionId(p_u64(req, "session_id")?);
                enforce_resource(caller, target_host, None, Some(sid.0))?;
                let binary_frames = p_bool_def(req, "binary_frames", false);
                let stream_id = if binary_frames {
                    p_u64_def(req, "stream_id", 0)
                } else {
                    0
                };
                let has_cols = lookup_param(req, "cols").is_some_and(|v| !v.is_null());
                let has_rows = lookup_param(req, "rows").is_some_and(|v| !v.is_null());
                let sizing_policy = p_str_def(req, "sizing_policy", "");
                let want_resize = has_cols && has_rows && sizing_policy == "follow-active";
                let (cols, rows) = if want_resize {
                    if !has_scopes(caller, Scope::TERM_WRITE) {
                        return Err(Problem::invalid(
                            "permission_denied: missing scope [term:write] for resize in terminal.attach",
                        ));
                    }
                    (
                        p_u64(req, "cols")?.clamp(1, 1000) as u16,
                        p_u64(req, "rows")?.clamp(1, 500) as u16,
                    )
                } else {
                    (0, 0)
                };
                let pcookie = self.ensure_ws_peer_binding(cfd, client_id, target_host)?;
                let att_rid = self.ws_v2.next_peer_req_id(cfd, target_host);
                self.ws_v2.record_remote_attach(
                    cfd,
                    target_host,
                    sid,
                    RemoteAttachedTerm {
                        binary_frames,
                        stream_id,
                        snapshot_request: att_rid,
                    },
                    PendingRemoteAttach {
                        sid,
                        deadline_ms: steady_now_ms().saturating_add(4000),
                        req_id: req_id.clone(),
                    },
                );
                if want_resize {
                    self.fleet.forward_from_client(
                        &self.ep,
                        pcookie,
                        Packet {
                            request_id: RequestId(0),
                            message: Message::TerminalResize(TerminalResize {
                                session_id: sid,
                                cols,
                                rows,
                                cell_w_px: 0,
                                cell_h_px: 0,
                            }),
                        },
                    );
                }
                self.fleet.forward_from_client(
                    &self.ep,
                    pcookie,
                    Packet {
                        request_id: RequestId(att_rid),
                        message: Message::TerminalAttach(TerminalAttach {
                            session_id: sid,
                            last_seen_generation: Generation(0),
                        }),
                    },
                );
                self.drain_fleet_actions();
                Ok(())
            })();
            if let Err(e) = res {
                self.ws_v2.send_client_json(
                    &self.ep,
                    cfd,
                    &json_err_response(req_id, map_problem_code(&e), &e.message),
                );
            }
            return;
        }

        if method == "terminal.detach" {
            let sid = match p_u64(req, "session_id") {
                Ok(v) => SessionId(v),
                Err(e) => {
                    self.ws_v2.send_client_json(
                        &self.ep,
                        cfd,
                        &json_err_response(req_id, map_problem_code(&e), &e.message),
                    );
                    return;
                }
            };
            if let Some((pcookie, cancelled)) = self.ws_v2.detach_remote_term(cfd, target_host, sid) {
                for p in cancelled {
                    self.ws_v2.send_client_json(
                        &self.ep,
                        cfd,
                        &json_err_response(&p.req_id, "cancelled", "cancelled"),
                    );
                }
                self.fleet.forward_from_client(
                    &self.ep,
                    pcookie,
                    Packet {
                        request_id: RequestId(0),
                        message: Message::TerminalDetach(TerminalDetach { session_id: sid }),
                    },
                );
                self.drain_fleet_actions();
            }
            self.ws_v2.send_client_json(
                &self.ep,
                cfd,
                &json_ok_response(
                    req_id,
                    json!({"session_id": sid.0.to_string(), "host": target_host, "detached": true}),
                ),
            );
            return;
        }

        if method == "transcript.subscribe" {
            let res: Result<(), Problem> = (|| {
                let sid = p_u64_def(req, "session_id", 0);
                let req_path = p_str_def(req, "path", "");
                let harness = p_str_def(req, "harness", "");
                let from_epoch = p_u64_def(req, "epoch", 0);
                let from_cursor = p_u64_def(req, "cursor", 0);
                let limit = p_u64_def(req, "limit", 0) as usize;
                if sid == 0 || !req_path.is_empty() {
                    return Err(Problem::invalid(
                        "permission_denied: remote transcript requires a session without a path override",
                    ));
                }
                if caller.resource_scoped() && !harness.is_empty() {
                    return Err(Problem::invalid(
                        "permission_denied: transcript must be resolved by session",
                    ));
                }
                enforce_resource(caller, target_host, None, Some(sid))?;
                let pcookie = self.ensure_ws_peer_binding(cfd, client_id, target_host)?;
                if self.ws_v2.pending_remote_transcript_count(cfd, target_host) >= 32 {
                    return Err(Problem::limit("too many transcript requests"));
                }
                let rid = self.ws_v2.next_peer_req_id(cfd, target_host);
                self.ws_v2.add_pending_remote_transcript(
                    cfd,
                    target_host,
                    rid,
                    PendingRemoteTranscript {
                        req_id: req_id.clone(),
                        sid,
                        from_epoch,
                        from_cursor,
                        limit,
                        harness: harness.clone(),
                        peer: target_host.to_string(),
                        path: String::new(),
                        deadline_ms: steady_now_ms().saturating_add(5000),
                    },
                );
                self.fleet.forward_from_client(
                    &self.ep,
                    pcookie,
                    Packet {
                        request_id: RequestId(rid),
                        message: Message::TranscriptFind(TranscriptFind {
                            session_id: SessionId(sid),
                            harness,
                            cwd: String::new(),
                            external_session_id: String::new(),
                        }),
                    },
                );
                self.drain_fleet_actions();
                Ok(())
            })();
            if let Err(e) = res {
                self.ws_v2.send_client_json(
                    &self.ep,
                    cfd,
                    &json_err_response(req_id, map_problem_code(&e), &e.message),
                );
            }
            return;
        }

        if method == "transcript.unsubscribe" {
            let sub_id = p_u64_def(req, "subscription_id", 0);
            let sid = p_u64_def(req, "session_id", 0);
            let req_path = p_str_def(req, "path", "");
            if sub_id == 0 && sid != 0 {
                if let Some((pcookie, cancelled, unwatches)) =
                    self.ws_v2
                        .cancel_remote_transcript_requests(cfd, target_host, sid)
                {
                    for r in cancelled {
                        self.ws_v2.send_client_json(
                            &self.ep,
                            cfd,
                            &json_err_response(&r.req_id, "cancelled", "subscription cancelled"),
                        );
                    }
                    for path in unwatches {
                        let rid = self.ws_v2.next_peer_req_id(cfd, target_host);
                        self.fleet.forward_from_client(
                            &self.ep,
                            pcookie,
                            Packet {
                                request_id: RequestId(rid),
                                message: Message::TranscriptUnwatch(TranscriptUnwatch { path }),
                            },
                        );
                    }
                    self.drain_fleet_actions();
                }
            }
            let (removed, unwatches) = self.ws_v2.unsubscribe_remote_transcripts(
                client_id,
                target_host,
                sub_id,
                sid,
                &req_path,
            );
            if !unwatches.is_empty() {
                if let Some(pcookie) = self.ws_v2.get_peer_binding_cookie(cfd, target_host) {
                    for path in unwatches {
                        let rid = self.ws_v2.next_peer_req_id(cfd, target_host);
                        self.fleet.forward_from_client(
                            &self.ep,
                            pcookie,
                            Packet {
                                request_id: RequestId(rid),
                                message: Message::TranscriptUnwatch(TranscriptUnwatch { path }),
                            },
                        );
                    }
                    self.drain_fleet_actions();
                }
            }
            self.ws_v2.send_client_json(
                &self.ep,
                cfd,
                &json_ok_response(req_id, json!({"removed": removed})),
            );
            return;
        }

        if method == "buffer.list" {
            self.ws_v2.send_client_json(
                &self.ep,
                cfd,
                &json_ok_response(req_id, json!({"host": target_host, "buffers": []})),
            );
            return;
        }

        if method == "tab.add_shell" {
            let prep: Result<(TabId, String, String, Vec<String>, u16, u16), Problem> = (|| {
                if let Some(peer) = self.fleet.peer_info(target_host) {
                    if (peer.capabilities & WIRE_CAP_WORKSPACE_EDITS) == 0 {
                        return Err(Problem::new(
                            ErrorCode::Version,
                            "peer lacks revision-checked workspace edits",
                        ));
                    }
                }
                let tid = TabId(p_u64(req, "tab_id")?);
                if !caller.allowed_session_ids.is_empty() {
                    return Err(Problem::invalid(
                        "permission_denied: session-constrained token cannot create shells",
                    ));
                }
                let mut pane_name = p_str_def(req, "name", "");
                if pane_name.is_empty() {
                    pane_name = p_str_def(req, "pane_name", "");
                }
                if pane_name.len() > 256 || !valid_utf8(pane_name.as_bytes()) {
                    return Err(Problem::invalid("invalid shell name"));
                }
                let req_cwd = p_str_def(req, "cwd", "");
                if req_cwd.len() > 4096 || req_cwd.as_bytes().contains(&0) {
                    return Err(Problem::invalid("invalid cwd"));
                }
                let cmd_str = p_str_def(req, "command", "");
                if cmd_str.len() > 8192 || cmd_str.as_bytes().contains(&0) {
                    return Err(Problem::invalid("invalid command"));
                }
                let mut argv = Vec::new();
                if let Some(av) = lookup_param(req, "argv").and_then(|v| v.as_array()) {
                    if !cmd_str.is_empty() {
                        return Err(Problem::invalid("argv and command are mutually exclusive"));
                    }
                    for el in av {
                        let s = el
                            .as_str()
                            .ok_or_else(|| Problem::invalid("argv entries must be strings"))?;
                        argv.push(s.to_string());
                    }
                } else if !cmd_str.is_empty() {
                    let sh = if Path::new("/bin/bash").exists() {
                        "/bin/bash"
                    } else {
                        "/bin/sh"
                    };
                    argv = vec![sh.into(), "-lc".into(), cmd_str];
                }
                let cols = p_u64_def(req, "cols", 80).clamp(1, 1000) as u16;
                let rows = p_u64_def(req, "rows", 24).clamp(1, 500) as u16;
                Ok((tid, pane_name, req_cwd, argv, cols, rows))
            })();
            match prep {
                Ok((tab_id, pane_name, req_cwd, argv, cols, rows)) => {
                    match self
                        .fleet
                        .call_peer(&self.ep, target_host, Message::WorkspaceGet(WorkspaceGet {}), 15_000)
                    {
                        Ok(call_id) => {
                            self.pending_fleet_rpcs.insert(
                                call_id,
                                PendingFleetRpc::WsV2TabAddShellFetch {
                                    cfd,
                                    client_id,
                                    req_id: req_id.clone(),
                                    target_host: target_host.to_string(),
                                    caller: caller.clone(),
                                    scope_text: scope_text.to_string(),
                                    should_audit,
                                    tab_id,
                                    pane_name,
                                    req_cwd,
                                    argv,
                                    cols,
                                    rows,
                                },
                            );
                            self.drain_fleet_actions();
                        }
                        Err(e) => {
                            self.ws_v2.send_client_json(
                                &self.ep,
                                cfd,
                                &json_err_response(req_id, map_problem_code(&e), &e.message),
                            );
                        }
                    }
                }
                Err(e) => {
                    self.ws_v2.send_client_json(
                        &self.ep,
                        cfd,
                        &json_err_response(req_id, map_problem_code(&e), &e.message),
                    );
                }
            }
            return;
        }

        if method == "tab.select_shell" {
            let prep: Result<(TabId, Option<u64>, Option<u32>), Problem> = (|| {
                let tid = TabId(p_u64(req, "tab_id")?);
                let req_sid = lookup_param(req, "session_id")
                    .filter(|v| !v.is_null())
                    .map(|v| {
                        v.as_u64()
                            .or_else(|| v.as_str().and_then(|s| s.parse::<u64>().ok()))
                            .filter(|&n| n > 0)
                            .ok_or_else(|| Problem::invalid("invalid session_id"))
                    })
                    .transpose()?;
                let req_idx = lookup_param(req, "index")
                    .filter(|v| !v.is_null())
                    .map(|v| {
                        let raw = v
                            .as_u64()
                            .ok_or_else(|| Problem::invalid("index must be an unsigned integer"))?;
                        if raw > 64 {
                            return Err(Problem::invalid("shell index out of range"));
                        }
                        Ok(raw as u32)
                    })
                    .transpose()?;
                if req_sid.is_none() && req_idx.is_none() {
                    return Err(Problem::invalid(
                        "tab.select_shell requires session_id or index",
                    ));
                }
                Ok((tid, req_sid, req_idx))
            })();
            match prep {
                Ok((tab_id, req_sid, req_idx)) => {
                    match self
                        .fleet
                        .call_peer(&self.ep, target_host, Message::WorkspaceGet(WorkspaceGet {}), 15_000)
                    {
                        Ok(call_id) => {
                            self.pending_fleet_rpcs.insert(
                                call_id,
                                PendingFleetRpc::WsV2TabSelectShellFetch {
                                    cfd,
                                    client_id,
                                    req_id: req_id.clone(),
                                    target_host: target_host.to_string(),
                                    caller: caller.clone(),
                                    scope_text: scope_text.to_string(),
                                    should_audit,
                                    tab_id,
                                    req_sid,
                                    req_idx,
                                },
                            );
                            self.drain_fleet_actions();
                        }
                        Err(e) => {
                            self.ws_v2.send_client_json(
                                &self.ep,
                                cfd,
                                &json_err_response(req_id, map_problem_code(&e), &e.message),
                            );
                        }
                    }
                }
                Err(e) => {
                    self.ws_v2.send_client_json(
                        &self.ep,
                        cfd,
                        &json_err_response(req_id, map_problem_code(&e), &e.message),
                    );
                }
            }
            return;
        }

        if method == "tab.rename" {
            let prep: Result<(TabId, String), Problem> = (|| {
                let tid = TabId(p_u64(req, "tab_id")?);
                let title = p_str(req, "title")?;
                Ok((tid, title))
            })();
            match prep {
                Ok((tab_id, title)) => {
                    match self
                        .fleet
                        .call_peer(&self.ep, target_host, Message::WorkspaceGet(WorkspaceGet {}), 15_000)
                    {
                        Ok(call_id) => {
                            self.pending_fleet_rpcs.insert(
                                call_id,
                                PendingFleetRpc::WsV2TabRenameFetch {
                                    cfd,
                                    client_id,
                                    req_id: req_id.clone(),
                                    target_host: target_host.to_string(),
                                    caller: caller.clone(),
                                    scope_text: scope_text.to_string(),
                                    should_audit,
                                    tab_id,
                                    title,
                                },
                            );
                            self.drain_fleet_actions();
                        }
                        Err(e) => {
                            self.ws_v2.send_client_json(
                                &self.ep,
                                cfd,
                                &json_err_response(req_id, map_problem_code(&e), &e.message),
                            );
                        }
                    }
                }
                Err(e) => {
                    self.ws_v2.send_client_json(
                        &self.ep,
                        cfd,
                        &json_err_response(req_id, map_problem_code(&e), &e.message),
                    );
                }
            }
            return;
        }

        // Standard request-response RPCs via fleet.call_peer.
        let mut watch_peer = false;
        let mut audit_target = method.to_string();
        let build: Result<(Message, Option<Value>), Problem> = (|| {
            match method {
                "workspace.get" => Ok((Message::WorkspaceGet(WorkspaceGet {}), None)),
                "terminal.list" => {
                    watch_peer = caller.auth_kind == "uds_peercred" && !caller.resource_scoped();
                    if watch_peer {
                        let _ = self.ensure_ws_peer_binding(cfd, client_id, target_host);
                    }
                    Ok((Message::TerminalList(TerminalList {}), None))
                }
                "terminal.create" => {
                    if !caller.allowed_session_ids.is_empty() {
                        return Err(Problem::invalid(
                            "permission_denied: session-constrained token cannot create terminals",
                        ));
                    }
                    let cols = p_u64_def(req, "cols", 80).clamp(1, 1000) as u16;
                    let rows = p_u64_def(req, "rows", 24).clamp(1, 500) as u16;
                    let cwd = p_str_def(req, "cwd", "");
                    let argv = lookup_param(req, "argv")
                        .and_then(|v| v.as_array())
                        .map(|a| {
                            a.iter()
                                .filter_map(|el| el.as_str().map(String::from))
                                .collect()
                        })
                        .unwrap_or_default();
                    audit_target = "terminal:new".into();
                    Ok((
                        Message::TerminalCreate(TerminalCreate {
                            cols,
                            rows,
                            cwd,
                            argv,
                        }),
                        None,
                    ))
                }
                "terminal.input" => {
                    let sid = SessionId(p_u64(req, "session_id")?);
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    let data = crate::ws_v2_dispatch::terminal_input_data(req)?;
                    audit_target = format!("session:{}", sid.0);
                    Ok((
                        Message::TerminalInputBytes(TerminalInputBytes {
                            session_id: sid,
                            bytes: WireBytes(data.into_bytes()),
                        }),
                        Some(json!({"session_id": sid.0.to_string(), "host": target_host, "ok": true})),
                    ))
                }
                "terminal.key" => {
                    let sid = SessionId(p_u64(req, "session_id")?);
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    let action = p_u64_def(req, "action", 1) as u8;
                    let mods = parse_ws_mods(lookup_param(req, "mods"))?;
                    let mut utf8 = p_str_def(req, "utf8", "");
                    let key = match lookup_param(req, "key") {
                        None | Some(Value::Null) => 0u32,
                        Some(v) if v.is_u64() => v.as_u64().unwrap() as u32,
                        Some(Value::String(s)) => {
                            if let Ok((k, u)) = parse_ws_key(s, (mods & 1) != 0) {
                                if utf8.is_empty() {
                                    utf8 = u;
                                }
                                k
                            } else if let Ok(n) = s.parse::<u32>() {
                                n
                            } else {
                                return Err(Problem::invalid(format!("unknown key: {s}")));
                            }
                        }
                        _ => return Err(Problem::invalid("invalid key field")),
                    };
                    Ok((
                        Message::TerminalKeyEvent(TerminalKeyEvent {
                            session_id: sid,
                            key,
                            action,
                            mods,
                            utf8: WireBytes(utf8.into_bytes()),
                        }),
                        Some(json!({"session_id": sid.0.to_string(), "host": target_host, "ok": true})),
                    ))
                }
                "terminal.paste" => {
                    let sid = SessionId(p_u64(req, "session_id")?);
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    let text = p_str(req, "text")?;
                    Ok((
                        Message::TerminalPaste(TerminalPaste {
                            session_id: sid,
                            utf8: WireBytes(text.into_bytes()),
                        }),
                        Some(json!({"session_id": sid.0.to_string(), "host": target_host, "ok": true})),
                    ))
                }
                "terminal.resize" => {
                    let sid = SessionId(p_u64(req, "session_id")?);
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    let cols = p_u64(req, "cols")?.clamp(1, 1000) as u16;
                    let rows = p_u64(req, "rows")?.clamp(1, 500) as u16;
                    Ok((
                        Message::TerminalResize(TerminalResize {
                            session_id: sid,
                            cols,
                            rows,
                            cell_w_px: p_u64_def(req, "cell_w_px", 0) as u16,
                            cell_h_px: p_u64_def(req, "cell_h_px", 0) as u16,
                        }),
                        Some(json!({"session_id": sid.0.to_string(), "host": target_host, "cols": cols, "rows": rows})),
                    ))
                }
                "terminal.close" => {
                    let sid = SessionId(p_u64(req, "session_id")?);
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    let sig = parse_signal_field(req, Some(libc::SIGHUP))?;
                    Ok((
                        Message::TerminalClose(TerminalClose {
                            session_id: sid,
                            signal: sig,
                        }),
                        Some(json!({"session_id": sid.0.to_string(), "host": target_host, "closed": true})),
                    ))
                }
                "terminal.signal" => {
                    let sid = SessionId(p_u64(req, "session_id")?);
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    let sig = parse_signal_field(req, None)?;
                    Ok((
                        Message::TerminalSendSignal(TerminalSendSignal {
                            session_id: sid,
                            signal: sig,
                        }),
                        Some(json!({"session_id": sid.0.to_string(), "host": target_host, "signal": sig})),
                    ))
                }
                "terminal.clear_flags" => {
                    let sid = SessionId(p_u64(req, "session_id")?);
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    Ok((
                        Message::TerminalClearFlags(TerminalClearFlags { session_id: sid }),
                        Some(json!({"session_id": sid.0.to_string(), "host": target_host, "ok": true})),
                    ))
                }
                "terminal.rename" => {
                    let sid = SessionId(p_u64(req, "session_id")?);
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    let name = p_str(req, "name")?;
                    Ok((
                        Message::TerminalRename(TerminalRename {
                            session_id: sid,
                            name: name.clone(),
                        }),
                        Some(json!({"session_id": sid.0.to_string(), "host": target_host, "name": name})),
                    ))
                }
                "terminal.scrollback" => {
                    let sid = SessionId(p_u64(req, "session_id")?);
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    let start_row = p_u64_def(req, "start_row", 0) as u32;
                    Ok((
                        Message::TerminalScrollbackRead(TerminalScrollbackRead {
                            session_id: sid,
                            start_row,
                            max_rows: p_u64_def(req, "max_rows", 200) as u32,
                        }),
                        Some(json!(start_row)),
                    ))
                }
                "terminal.blocks" => {
                    let sid = SessionId(p_u64(req, "session_id")?);
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    Ok((
                        Message::TerminalBlocksRead(TerminalBlocksRead {
                            session_id: sid,
                            max_blocks: p_u64_def(req, "max_blocks", 16) as u32,
                        }),
                        None,
                    ))
                }
                "terminal.register_session" => {
                    let sid = SessionId(p_u64(req, "session_id")?);
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    Ok((
                        Message::TerminalSessionRegister(TerminalSessionRegister {
                            session_id: sid,
                            harness: p_str(req, "harness")?,
                            external_session_id: p_str(req, "external_session_id")?,
                            cwd: p_str_def(req, "cwd", ""),
                        }),
                        Some(json!({"session_id": sid.0.to_string(), "host": target_host, "ok": true})),
                    ))
                }
                "space.create" => Ok((
                    Message::SpaceCreate(SpaceCreate {
                        name: p_str(req, "name")?,
                        cwd: p_str_def(req, "cwd", ""),
                        labels: Vec::new(),
                        meta_json: p_str_def(req, "meta_json", ""),
                    }),
                    None,
                )),
                "space.rename" => {
                    let sp_id = SpaceId(p_u64(req, "space_id")?);
                    enforce_resource(caller, target_host, Some(sp_id.0), None)?;
                    let name = p_str(req, "name")?;
                    let ws = self
                        .fleet
                        .peer_workspace(target_host)
                        .ok_or_else(|| Problem::missing("unknown fleet peer"))?;
                    let existing = ws
                        .spaces
                        .iter()
                        .find(|s| s.space_id == sp_id)
                        .ok_or_else(|| Problem::missing("unknown space"))?;
                    let upd = SpaceUpdate {
                        space_id: sp_id,
                        name,
                        cwd: existing.cwd.clone(),
                        active_tab_id: existing.active_tab_id,
                        labels: existing.labels.clone(),
                        meta_json: existing.meta_json.clone(),
                    };
                    Ok((
                        Message::SpaceUpdateIfRevision(SpaceUpdateIfRevision {
                            workspace_rev: ws.workspace_rev,
                            update: upd,
                        }),
                        None,
                    ))
                }
                "space.update" => {
                    let sp_id = SpaceId(p_u64(req, "space_id")?);
                    enforce_resource(caller, target_host, Some(sp_id.0), None)?;
                    let upd = SpaceUpdate {
                        space_id: sp_id,
                        name: p_str_def(req, "name", ""),
                        cwd: p_str_def(req, "cwd", ""),
                        active_tab_id: TabId(p_u64_def(req, "active_tab_id", 0)),
                        labels: Vec::new(),
                        meta_json: p_str_def(req, "meta_json", ""),
                    };
                    if let Some(rev) = lookup_param(req, "workspace_rev")
                        .and_then(|v| v.as_u64().or_else(|| v.as_str()?.parse().ok()))
                    {
                        Ok((
                            Message::SpaceUpdateIfRevision(SpaceUpdateIfRevision {
                                workspace_rev: rev,
                                update: upd,
                            }),
                            None,
                        ))
                    } else {
                        Ok((Message::SpaceUpdate(upd), None))
                    }
                }
                "space.delete" => {
                    let sp_id = SpaceId(p_u64(req, "space_id")?);
                    enforce_resource(caller, target_host, Some(sp_id.0), None)?;
                    Ok((
                        Message::SpaceDelete(SpaceDelete { space_id: sp_id }),
                        Some(json!({"space_id": sp_id.0.to_string(), "host": target_host, "deleted": true})),
                    ))
                }
                "space.select" => {
                    let sp_id = SpaceId(p_u64(req, "space_id")?);
                    enforce_resource(caller, target_host, Some(sp_id.0), None)?;
                    Ok((
                        Message::SpaceSelect(SpaceSelect { space_id: sp_id }),
                        Some(json!({"space_id": sp_id.0.to_string(), "host": target_host, "selected": true})),
                    ))
                }
                "tab.create" => {
                    let sp_id = SpaceId(p_u64(req, "space_id")?);
                    enforce_resource(caller, target_host, Some(sp_id.0), None)?;
                    audit_target = format!("space:{}", sp_id.0);
                    let title = p_str_def(req, "title", "Shell");
                    let mut labels = Vec::new();
                    if let Some(arr) = lookup_param(req, "labels").and_then(|v| v.as_array()) {
                        for el in arr {
                            if let Some(o) = el.as_object() {
                                labels.push(Label {
                                    key: o.get("key").and_then(|v| v.as_str()).unwrap_or("").to_string(),
                                    value: o.get("value").and_then(|v| v.as_str()).unwrap_or("").to_string(),
                                });
                            }
                        }
                    }
                    let mut nodes = Vec::new();
                    if let Some(arr) = lookup_param(req, "nodes").and_then(|v| v.as_array()) {
                        for el in arr {
                            let Some(o) = el.as_object() else {
                                continue;
                            };
                            let is_split = o.get("is_split").and_then(|v| v.as_bool()).unwrap_or(false);
                            let kind = match o.get("kind").and_then(|v| v.as_str()) {
                                Some("editor") => PaneKind::Editor,
                                Some("custom") => PaneKind::Custom,
                                _ => PaneKind::Terminal,
                            };
                            let sid = SessionId(
                                o.get("session_id")
                                    .and_then(|v| v.as_u64().or_else(|| v.as_str()?.parse().ok()))
                                    .unwrap_or(0),
                            );
                            if !is_split && kind == PaneKind::Terminal && sid.0 != 0 {
                                enforce_resource(caller, target_host, Some(sp_id.0), Some(sid.0))?;
                            }
                            let bid = BufferId(
                                o.get("buffer_id")
                                    .and_then(|v| v.as_u64().or_else(|| v.as_str()?.parse().ok()))
                                    .unwrap_or(0),
                            );
                            nodes.push(SplitNode {
                                is_split,
                                vertical: o.get("vertical").and_then(|v| v.as_bool()).unwrap_or(false),
                                ratio_milli: o.get("ratio_milli").and_then(|v| v.as_u64()).unwrap_or(500) as u32,
                                first: o.get("first").and_then(|v| v.as_u64()).unwrap_or(0) as u32,
                                second: o.get("second").and_then(|v| v.as_u64()).unwrap_or(0) as u32,
                                kind,
                                session_id: sid,
                                buffer_id: bid,
                                pane_name: o.get("pane_name").and_then(|v| v.as_str()).unwrap_or("").to_string(),
                                keep: KeepSpec::default(),
                            });
                        }
                    }
                    if nodes.is_empty() {
                        let sid = SessionId(p_u64_def(req, "session_id", 0));
                        if sid.0 != 0 {
                            enforce_resource(caller, target_host, Some(sp_id.0), Some(sid.0))?;
                        }
                        nodes.push(SplitNode {
                            is_split: false,
                            vertical: false,
                            ratio_milli: 500,
                            first: 0,
                            second: 0,
                            kind: PaneKind::Terminal,
                            session_id: sid,
                            buffer_id: Default::default(),
                            pane_name: p_str_def(req, "pane_name", ""),
                            keep: KeepSpec::default(),
                        });
                    }
                    Ok((
                        Message::TabCreate(TabCreate {
                            space_id: sp_id,
                            title,
                            pinned: p_bool_def(req, "pinned", false),
                            nodes,
                            labels,
                            meta_json: p_str_def(req, "meta_json", ""),
                        }),
                        None,
                    ))
                }
                "tab.update" => {
                    let tab_id = TabId(p_u64(req, "tab_id")?);
                    let rev_opt = lookup_param(req, "workspace_rev")
                        .and_then(|v| v.as_u64().or_else(|| v.as_str()?.parse().ok()));
                    let nodes_param = lookup_param(req, "nodes").and_then(|v| v.as_array());
                    let existing_tab = self
                        .fleet
                        .peer_workspace(target_host)
                        .and_then(|ws| ws.tabs.iter().find(|t| t.tab_id == tab_id))
                        .cloned();
                    let active_leaf = p_u64_def(
                        req,
                        "active_leaf",
                        existing_tab.as_ref().map(|t| t.active_leaf as u64).unwrap_or(0),
                    ) as u32;
                    let nodes = if let Some(arr) = nodes_param {
                        if arr.is_empty() || arr.len() > 64 || (active_leaf as usize) >= arr.len() {
                            return Err(Problem::invalid("invalid flat tab"));
                        }
                        let mut flat_tab = existing_tab.clone();
                        if let Some(ft) = flat_tab.as_mut() {
                            flatten_tab_nodes(ft);
                        }
                        let mut out = Vec::with_capacity(arr.len());
                        for el in arr {
                            let Some(o) = el.as_object() else {
                                return Err(Problem::invalid("invalid node"));
                            };
                            if let Some(orig_v) = o.get("origin") {
                                let idx = orig_v
                                    .as_u64()
                                    .or_else(|| orig_v.as_str()?.parse::<u64>().ok())
                                    .ok_or_else(|| Problem::invalid("invalid shell origin"))?
                                    as usize;
                                let ft = flat_tab
                                    .as_ref()
                                    .ok_or_else(|| Problem::missing("unknown tab"))?;
                                let leaf = ft
                                    .nodes
                                    .get(idx)
                                    .ok_or_else(|| Problem::invalid("invalid shell origin"))?;
                                out.push(leaf.clone());
                            } else {
                                let kind_s = o.get("kind").and_then(|v| v.as_str()).unwrap_or("terminal");
                                let kind = if kind_s == "editor" {
                                    PaneKind::Editor
                                } else {
                                    PaneKind::Terminal
                                };
                                let sid = o
                                    .get("session_id")
                                    .and_then(|v| v.as_u64().or_else(|| v.as_str()?.parse().ok()))
                                    .unwrap_or(0);
                                let bid = o
                                    .get("buffer_id")
                                    .and_then(|v| v.as_u64().or_else(|| v.as_str()?.parse().ok()))
                                    .unwrap_or(0);
                                out.push(SplitNode {
                                    is_split: false,
                                    vertical: false,
                                    ratio_milli: 500,
                                    first: 0,
                                    second: 0,
                                    kind,
                                    session_id: SessionId(sid),
                                    buffer_id: side2_proto::BufferId(bid),
                                    pane_name: o
                                        .get("pane_name")
                                        .and_then(|v| v.as_str())
                                        .unwrap_or("")
                                        .to_string(),
                                    keep: KeepSpec::default(),
                                });
                            }
                        }
                        out
                    } else {
                        existing_tab.as_ref().map(|t| t.nodes.clone()).unwrap_or_default()
                    };
                    let title = lookup_param(req, "title")
                        .and_then(|v| v.as_str())
                        .map(String::from)
                        .or_else(|| existing_tab.as_ref().map(|t| t.title.clone()))
                        .unwrap_or_default();
                    let pinned = lookup_param(req, "pinned")
                        .and_then(|v| v.as_bool())
                        .or_else(|| existing_tab.as_ref().map(|t| t.pinned))
                        .unwrap_or(false);
                    let labels = existing_tab
                        .as_ref()
                        .map(|t| t.labels.clone())
                        .unwrap_or_default();
                    let meta_json = lookup_param(req, "meta_json")
                        .and_then(|v| v.as_str())
                        .map(String::from)
                        .or_else(|| existing_tab.as_ref().map(|t| t.meta_json.clone()))
                        .unwrap_or_default();
                    let upd = TabUpdate {
                        tab_id,
                        title,
                        pinned,
                        active_leaf,
                        nodes,
                        labels,
                        meta_json,
                    };
                    if let Some(rev) = rev_opt {
                        Ok((
                            Message::TabUpdateIfRevision(TabUpdateIfRevision {
                                workspace_rev: rev,
                                update: upd,
                            }),
                            None,
                        ))
                    } else {
                        Ok((Message::TabUpdate(upd), None))
                    }
                }
                "agent.list" => {
                    if caller.auth_kind != "uds_peercred" || caller.resource_scoped() {
                        return Err(Problem::invalid(
                            "permission_denied: local desktop required",
                        ));
                    }
                    Ok((Message::AgentStatusList(AgentStatusList {}), None))
                }
                "tab.reorder" => {
                    let sp_id = SpaceId(p_u64(req, "space_id")?);
                    enforce_resource(caller, target_host, Some(sp_id.0), None)?;
                    let order = lookup_param(req, "tab_order")
                        .and_then(|v| v.as_array())
                        .ok_or_else(|| Problem::invalid("missing tab_order"))?
                        .iter()
                        .filter_map(|v| {
                            v.as_u64()
                                .or_else(|| v.as_str()?.parse::<u64>().ok())
                                .map(TabId)
                        })
                        .collect();
                    Ok((
                        Message::TabReorder(TabReorder {
                            space_id: sp_id,
                            tab_order: order,
                        }),
                        Some(json!({"space_id": sp_id.0.to_string(), "host": target_host, "ok": true})),
                    ))
                }
                "tab.close" => {
                    let tab_id = TabId(p_u64(req, "tab_id")?);
                    if let Some(rev) = lookup_param(req, "workspace_rev")
                        .and_then(|v| v.as_u64().or_else(|| v.as_str()?.parse().ok()))
                    {
                        Ok((
                            Message::TabCloseIfRevision(TabCloseIfRevision {
                                workspace_rev: rev,
                                tab_id,
                            }),
                            Some(json!({"tab_id": tab_id.0.to_string(), "host": target_host, "closed": true})),
                        ))
                    } else {
                        Ok((
                            Message::TabClose(TabClose { tab_id }),
                            Some(json!({"tab_id": tab_id.0.to_string(), "host": target_host, "closed": true})),
                        ))
                    }
                }
                "tab.select" => {
                    let sp_id = SpaceId(p_u64(req, "space_id")?);
                    let tab_id = TabId(p_u64(req, "tab_id")?);
                    enforce_resource(caller, target_host, Some(sp_id.0), None)?;
                    Ok((
                        Message::TabSelect(TabSelect {
                            space_id: sp_id,
                            tab_id,
                        }),
                        Some(json!({"space_id": sp_id.0.to_string(), "tab_id": tab_id.0.to_string(), "host": target_host, "selected": true})),
                    ))
                }
                "prompt.list" => Ok((Message::PromptsV2Read(side2_proto::PromptsV2Read {}), None)),
                "prompt.answer" => {
                    let ans: PromptV2Answer = build_prompt_v2_answer_from_ws(req)?;
                    Ok((Message::PromptV2Answer(ans), None))
                }
                "image.upload" => {
                    let obj = req
                        .as_object()
                        .ok_or_else(|| Problem::invalid("invalid image upload"))?;
                    for key in obj.keys() {
                        if !matches!(
                            key.as_str(),
                            "id" | "type" | "host" | "session_id" | "mime_type" | "data_base64"
                        ) {
                            return Err(Problem::invalid("unexpected image upload field"));
                        }
                    }
                    let sid = SessionId(p_u64(req, "session_id")?);
                    if sid.0 == 0 {
                        return Err(Problem::invalid("expected a canonical image destination"));
                    }
                    enforce_resource(caller, target_host, None, Some(sid.0))?;
                    if p_str(req, "mime_type")? != "image/png" {
                        return Err(Problem::invalid("expected image/png"));
                    }
                    let b64 = p_str(req, "data_base64")?;
                    let png = parse_strict_base64(&b64)?;
                    audit_target = format!("session:{}", sid.0);
                    Ok((
                        Message::ImageUpload(ImageUpload {
                            session_id: sid,
                            png: WireBytes(png),
                        }),
                        None,
                    ))
                }
                "image.fetch" => {
                    let path = p_str(req, "path")?;
                    let cwd = p_str_def(req, "cwd", "");
                    let max_bytes = p_u64_def(req, "max_bytes", 10 * 1024 * 1024) as u32;
                    Ok((
                        Message::ImageFetch(ImageFetch {
                            path,
                            cwd,
                            max_bytes,
                        }),
                        None,
                    ))
                }
                "transcript.find" => Ok((
                    Message::TranscriptFind(TranscriptFind {
                        session_id: SessionId(p_u64_def(req, "session_id", 0)),
                        harness: p_str_def(req, "harness", ""),
                        cwd: p_str_def(req, "cwd", ""),
                        external_session_id: p_str_def(req, "external_session_id", ""),
                    }),
                    None,
                )),
                "transcript.tail" => Ok((
                    Message::TranscriptTail(TranscriptTail {
                        path: p_str(req, "path")?,
                        offset: p_u64_def(req, "offset", 0),
                        max_bytes: p_u64_def(req, "max_bytes", 65536) as u32,
                    }),
                    None,
                )),
                _ => Err(Problem::new(
                    ErrorCode::Version,
                    format!("unsupported remote method: {method}"),
                )),
            }
        })();

        let (msg, extra) = match build {
            Ok(pair) => pair,
            Err(e) => {
                self.ws_v2.send_client_json(
                    &self.ep,
                    cfd,
                    &json_err_response(req_id, map_problem_code(&e), &e.message),
                );
                return;
            }
        };

        match self.fleet.call_peer(&self.ep, target_host, msg, 15_000) {
            Ok(call_id) => {
                self.pending_fleet_rpcs.insert(
                    call_id,
                    PendingFleetRpc::WsV2 {
                        cfd,
                        client_id,
                        req_id: req_id.clone(),
                        method: method.to_string(),
                        target_host: target_host.to_string(),
                        caller: caller.clone(),
                        scope_text: scope_text.to_string(),
                        audit_target,
                        should_audit,
                        watch_peer,
                        extra,
                    },
                );
                self.drain_fleet_actions();
            }
            Err(e) => {
                self.ws_v2.send_client_json(
                    &self.ep,
                    cfd,
                    &json_err_response(req_id, map_problem_code(&e), &e.message),
                );
            }
        }
    }

    // -----------------------------------------------------------------------
    // All 13 `mesh.*` WS v2 methods + single-slot non-blocking worker
    // -----------------------------------------------------------------------

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn dispatch_mesh_ws_v2(
        &mut self,
        cfd: RawFd,
        client_id: u64,
        req_id: &Value,
        method: &str,
        req: &Value,
        caller: &CallerContext,
        scope_text: &str,
        audit_target: &mut String,
    ) -> Result<Option<Value>, Problem> {
        let mesh_listen = self
            .mesh_server
            .as_ref()
            .map(|m| m.listen_address().to_string())
            .unwrap_or_default();

        match method {
            "mesh.identity" => {
                let hi = &self.host_identity;
                *audit_target = format!("peer:{}", hi.short_id());
                Ok(Some(json!({
                    "peer_id": format!("peer-{}", hi.short_id()),
                    "label": self.local_host,
                    "fingerprint": hi.fingerprint_hex,
                    "short_id": hi.short_id(),
                    "pubkey_pem": hi.public_key_pem,
                    "mesh_listen": mesh_listen,
                })))
            }
            "mesh.invite" => {
                let Some(kp) = self.known_peers.as_ref() else {
                    return Err(Problem::io("mesh store unavailable"));
                };
                let label = p_str(req, "label")?;
                let scopes = parse_scopes_param(
                    req,
                    "scopes",
                    Scope::FLEET_READ | Scope::WORKSPACE_READ | Scope::TERM_META,
                )?;
                let ttl_ms = p_u64_def(req, "ttl_ms", 15 * 60 * 1000);
                let addr = p_str_def(req, "addr", &mesh_listen);
                let inv = kp.create_invite(&label, scopes, ttl_ms, wall_now_ms())?;
                let uri = format!(
                    "side2://mesh-join?addr={}&fp={}&invite={}&token={}",
                    url_encode(&addr),
                    inv.inviter_fingerprint,
                    inv.invite_id,
                    inv.one_time_secret_hex
                );
                *audit_target = format!("invite:{}", inv.invite_id);
                Ok(Some(json!({
                    "invite_id": inv.invite_id,
                    "label": label,
                    "short_code": inv.short_code,
                    "fingerprint": inv.inviter_fingerprint,
                    "secret": inv.one_time_secret_hex,
                    "addr": addr,
                    "scopes": format_scopes(scopes),
                    "expires_at_ms": inv.expires_at_ms,
                    "uri": uri,
                })))
            }
            "mesh.list" => {
                let Some(kp) = self.known_peers.as_ref() else {
                    return Err(Problem::io("mesh store unavailable"));
                };
                let wall = wall_now_ms();
                let peers: Vec<Value> = kp.list_peers(true).iter().map(json_peer_pin).collect();
                let invites: Vec<Value> = kp
                    .list_invites(true)
                    .iter()
                    .map(|inv| json_mesh_invite(inv, wall))
                    .collect();
                *audit_target = "mesh".into();
                Ok(Some(json!({ "peers": peers, "invites": invites })))
            }
            "mesh.revoke" => {
                let Some(kp) = self.known_peers.as_ref() else {
                    return Err(Problem::io("mesh store unavailable"));
                };
                let target = p_str(req, "peer_id")?;
                let revoked = kp.revoke_peer(&target, wall_now_ms())?;
                if revoked {
                    if let Some(call) = self.mesh_call.as_ref() {
                        call.cancel.store(true, Ordering::Relaxed);
                    }
                }
                *audit_target = format!("peer:{target}");
                Ok(Some(json!({ "peer_id": target, "revoked": revoked })))
            }
            "mesh.join" => {
                if self.known_peers.is_none() {
                    return Err(Problem::io("mesh store unavailable"));
                }
                let addr = p_str(req, "addr")?;
                let fp = p_str(req, "fingerprint")?.trim().to_ascii_lowercase();
                let invite_id = p_str(req, "invite_id")?;
                let secret = p_str(req, "secret")?;
                let joiner_label = p_str_def(req, "label", &self.local_host);
                let scopes = parse_scopes_param(
                    req,
                    "scopes",
                    Scope::FLEET_READ | Scope::WORKSPACE_READ | Scope::TERM_META,
                )?;
                if fp == self.host_identity.fingerprint_hex {
                    return Err(Problem::invalid("cannot mesh join self"));
                }
                let mut endpoints: Vec<String> = lookup_param(req, "endpoints")
                    .and_then(|v| v.as_array())
                    .map(|a| {
                        a.iter()
                            .filter_map(|el| el.as_str().filter(|s| !s.is_empty()).map(String::from))
                            .collect()
                    })
                    .unwrap_or_default();
                if endpoints.is_empty() && !mesh_listen.is_empty() {
                    endpoints.push(mesh_listen);
                }
                let ident = self.host_identity.clone();
                self.start_mesh_async(
                    cfd,
                    client_id,
                    req_id.clone(),
                    method,
                    caller,
                    scope_text,
                    "mesh:join",
                    move |cancel| {
                        let reply = mesh_client_join(
                            &ident,
                            &addr,
                            &fp,
                            &invite_id,
                            &secret,
                            &joiner_label,
                            &endpoints,
                            5000,
                            Some(cancel),
                        )?;
                        Ok(MeshAsyncOutcome::Join {
                            reply,
                            addr,
                            scopes,
                        })
                    },
                )?;
                Ok(None)
            }
            "mesh.ping" => {
                let Some(kp) = self.known_peers.as_ref() else {
                    return Err(Problem::io("mesh store unavailable"));
                };
                let mut addr = p_str_def(req, "addr", "");
                let mut fp = p_str_def(req, "fingerprint", "").trim().to_ascii_lowercase();
                let peer_id = p_str_def(req, "peer_id", "");
                if !peer_id.is_empty() && (addr.is_empty() || fp.is_empty()) {
                    let Some(peer) = kp.find_peer(&peer_id) else {
                        return Err(Problem::missing(format!("unknown mesh peer: {peer_id}")));
                    };
                    if fp.is_empty() {
                        fp = peer.fingerprint;
                    }
                    if addr.is_empty() {
                        if let Some(ep) = peer.endpoints.first() {
                            addr = ep.clone();
                        }
                    }
                }
                if addr.is_empty() || fp.is_empty() {
                    return Err(Problem::invalid(
                        "mesh.ping requires peer_id or (addr, fingerprint)",
                    ));
                }
                let ident = self.host_identity.clone();
                self.start_mesh_async(
                    cfd,
                    client_id,
                    req_id.clone(),
                    method,
                    caller,
                    scope_text,
                    "mesh:ping",
                    move |cancel| {
                        let reply = mesh_client_ping(&ident, &addr, &fp, 5000, Some(cancel))?;
                        Ok(MeshAsyncOutcome::Ping(reply))
                    },
                )?;
                Ok(None)
            }
            "mesh.publish_release" => {
                let (Some(cache), Some(trust)) =
                    (self.release_cache.clone(), self.release_trust.clone())
                else {
                    return Err(Problem::io("release store unavailable"));
                };
                let binary_path = p_str(req, "binary_path")?;
                let manifest_path = p_str_def(req, "manifest_path", "");
                let mut manifest_json = p_str_def(req, "manifest_json", "");
                if manifest_json.is_empty() {
                    if let Some(mj) = lookup_param(req, "manifest").filter(|v| v.is_object()) {
                        manifest_json = mj.to_string();
                    } else if !manifest_path.is_empty() {
                        manifest_json = read_small_text_file(&manifest_path, 64 * 1024)?;
                    } else {
                        return Err(Problem::invalid(
                            "mesh.publish_release requires manifest_path or manifest_json",
                        ));
                    }
                }
                let keys_path = self.trusted_release_keys_path.clone();
                let wall = wall_now_ms();
                self.start_mesh_async(
                    cfd,
                    client_id,
                    req_id.clone(),
                    method,
                    caller,
                    scope_text,
                    "release:publish",
                    move |cancel| {
                        let keys = TrustedReleaseKeys::load_file(&keys_path)?;
                        if cancel.load(Ordering::Relaxed) {
                            return Err(Problem::io("mesh operation cancelled"));
                        }
                        let published = cache.publish_local(
                            &binary_path,
                            &manifest_json,
                            &keys,
                            &HostReleaseCaps::local_default(),
                            wall,
                            Some(&trust),
                            true,
                            true,
                        )?;
                        let cached_path = cache
                            .get(&published.sha256)
                            .map(|c| c.binary_path)
                            .unwrap_or_default();
                        Ok(MeshAsyncOutcome::PublishStaged {
                            published,
                            binary_path: cached_path,
                        })
                    },
                )?;
                Ok(None)
            }
            "mesh.sync_release" => {
                let (Some(cache), Some(trust), Some(kp)) = (
                    self.release_cache.clone(),
                    self.release_trust.clone(),
                    self.known_peers.clone(),
                ) else {
                    return Err(Problem::io("release sync store unavailable"));
                };
                let mode = if self.auto_update_mode.is_empty() {
                    "stage".to_string()
                } else {
                    self.auto_update_mode.clone()
                };
                if mode == "off" {
                    self.audit_ws(
                        caller,
                        &self.local_host.clone(),
                        "mesh.sync_release",
                        scope_text,
                        "release:sync",
                        "deny",
                        "auto_update_off",
                    );
                    return Ok(Some(json!({
                        "status": "auto_update_off",
                        "auto_update_mode": "off",
                        "message": "auto-update is disabled (SIDE2_AUTO_UPDATE=off)",
                    })));
                }
                let default_ch = if self.update_channel.is_empty() {
                    "stable"
                } else {
                    &self.update_channel
                };
                let channel = p_str_def(req, "channel", default_ch);
                let want_apply = mode == "apply" || p_bool_def(req, "apply", false);

                let mut peer_addr = p_str_def(req, "peer_addr", "");
                if peer_addr.is_empty() {
                    peer_addr = p_str_def(req, "addr", "");
                }
                let mut peer_fp = p_str_def(req, "peer_fingerprint", "")
                    .trim()
                    .to_ascii_lowercase();
                if peer_fp.is_empty() {
                    peer_fp = p_str_def(req, "fingerprint", "").trim().to_ascii_lowercase();
                }
                let peer_id = p_str_def(req, "peer_id", "");

                let mut targets: Vec<(String, String)> = Vec::new();
                if !peer_id.is_empty() {
                    let Some(p) = kp.find_peer(&peer_id).filter(|p| p.is_active()) else {
                        return Err(Problem::missing(format!(
                            "unknown or revoked mesh peer: {peer_id}"
                        )));
                    };
                    let a = if !peer_addr.is_empty() {
                        peer_addr
                    } else {
                        p.endpoints.first().cloned().unwrap_or_default()
                    };
                    let f = if !peer_fp.is_empty() {
                        peer_fp
                    } else {
                        p.fingerprint
                    };
                    if a.is_empty() || f.is_empty() {
                        return Err(Problem::invalid(format!(
                            "mesh peer has no endpoint address: {peer_id}"
                        )));
                    }
                    targets.push((a, f));
                } else if !peer_addr.is_empty() || !peer_fp.is_empty() {
                    if peer_fp.is_empty() {
                        for p in kp.list_peers(false) {
                            if p.is_active() && p.endpoints.iter().any(|e| e == &peer_addr) {
                                peer_fp = p.fingerprint;
                                break;
                            }
                        }
                    } else if peer_addr.is_empty() {
                        if let Some(p) = kp.find_active_peer_by_fingerprint(&peer_fp) {
                            if let Some(ep) = p.endpoints.first() {
                                peer_addr = ep.clone();
                            }
                        }
                    }
                    if peer_addr.is_empty() || peer_fp.is_empty() {
                        return Err(Problem::invalid(
                            "mesh.sync_release requires pinned peer (peer_addr & peer_fingerprint)",
                        ));
                    }
                    targets.push((peer_addr, peer_fp));
                } else {
                    for p in kp.list_peers(false) {
                        if p.is_active() {
                            if let Some(ep) = p.endpoints.first() {
                                targets.push((ep.clone(), p.fingerprint));
                            }
                        }
                    }
                    if targets.is_empty() {
                        return Ok(Some(json!({
                            "status": "no_peers",
                            "auto_update_mode": mode,
                            "channel": channel,
                            "message": "no active pinned peers with endpoints",
                        })));
                    }
                }

                let ident = self.host_identity.clone();
                let keys_path = self.trusted_release_keys_path.clone();
                let wall = wall_now_ms();
                self.start_mesh_async(
                    cfd,
                    client_id,
                    req_id.clone(),
                    method,
                    caller,
                    scope_text,
                    "release:sync",
                    move |cancel| {
                        let trusted = TrustedReleaseKeys::load_file(&keys_path)?;
                        let caps = HostReleaseCaps::local_default();
                        let mut last_err = String::new();
                        for (addr, fp) in &targets {
                            if cancel.load(Ordering::Relaxed) {
                                return Err(Problem::io("mesh operation cancelled"));
                            }
                            match mesh_client_pull_release(
                                &ident,
                                addr,
                                fp,
                                &channel,
                                &caps,
                                &trusted,
                                &trust,
                                &cache,
                                wall,
                                false,
                                30_000,
                                Some(cancel.clone()),
                            ) {
                                Ok(pulled) if pulled.has_release => {
                                    return Ok(MeshAsyncOutcome::SyncPulled {
                                        pulled,
                                        addr: addr.clone(),
                                        fp: fp.clone(),
                                        mode,
                                        channel,
                                        want_apply,
                                    });
                                }
                                Ok(_) => continue,
                                Err(e) => {
                                    if targets.len() == 1 {
                                        return Err(e);
                                    }
                                    last_err = e.message;
                                }
                            }
                        }
                        if !last_err.is_empty() {
                            return Err(Problem::invalid(last_err));
                        }
                        Ok(MeshAsyncOutcome::SyncNoRelease { mode, channel })
                    },
                )?;
                Ok(None)
            }
            "mesh.update_status" => {
                let (Some(cache), Some(trust)) =
                    (self.release_cache.as_ref(), self.release_trust.as_ref())
                else {
                    return Err(Problem::io("release store unavailable"));
                };
                if let Err(e) = trust.load() {
                    log_warn("release", &format!("reload update_trust.json warning: {e}"));
                }
                let mode = if self.auto_update_mode.is_empty() {
                    "stage"
                } else {
                    &self.auto_update_mode
                };
                let channel = if self.update_channel.is_empty() {
                    "stable"
                } else {
                    &self.update_channel
                };
                let latest = cache.latest_for(
                    channel,
                    current_target_os(),
                    current_target_arch(),
                    Some(trust),
                );
                let staged_latest = latest
                    .as_ref()
                    .map(json_cached_release)
                    .unwrap_or(Value::Null);
                let mut key_ids = Vec::new();
                if !self.trusted_release_keys_path.as_os_str().is_empty() {
                    if let Ok(tk) = TrustedReleaseKeys::load_file(&self.trusted_release_keys_path) {
                        key_ids = tk.keys().keys().cloned().collect();
                    }
                }
                Ok(Some(json!({
                    "auto_update_mode": mode,
                    "channel": channel,
                    "release_root": self.release_root.to_string_lossy(),
                    "trusted_keys_path": self.trusted_release_keys_path.to_string_lossy(),
                    "trusted_key_ids": key_ids,
                    "trust_status": trust.status_value(),
                    "staged_latest": staged_latest,
                    "current_version": current_release_version(),
                    "current_sha256": self.current_exe_sha256,
                })))
            }
            "mesh.config_publish" => {
                let Some(cfg) = self.mesh_config.as_ref() else {
                    return Err(Problem::io("mesh config store unavailable"));
                };
                let mut bundle_str = p_str_def(req, "bundle_json", "");
                if bundle_str.is_empty() {
                    if let Some(bj) = lookup_param(req, "bundle").filter(|v| v.is_object()) {
                        bundle_str = bj.to_string();
                    } else {
                        return Err(Problem::invalid(
                            "mesh.config_publish requires bundle_json or bundle object",
                        ));
                    }
                }
                let force_resolve = p_bool_def(req, "force_resolve", false);
                if let Err(e) = cfg.reload_trusted_keys() {
                    log_warn("mesh_config", &format!("reload trusted config keys: {e}"));
                }
                let res = cfg.verify_and_apply(&bundle_str, wall_now_ms(), force_resolve);
                let st_name = config_apply_status_name(res.status);
                *audit_target = if let Some(a) = res.applied.as_ref() {
                    format!("config:{}", a.ns)
                } else if let Some(c) = res.conflict.as_ref() {
                    format!("config:{}", c.ns)
                } else {
                    "config:publish".into()
                };
                if res.ok() {
                    let app = res.applied.unwrap();
                    return Ok(Some(json!({
                        "applied": true,
                        "status": st_name,
                        "message": res.message,
                        "namespace": app.ns,
                        "revision": app.revision,
                        "sha256": app.sha256,
                    })));
                }
                if res.status == ConfigApplyStatus::Conflict {
                    if let Some(c) = res.conflict {
                        return Ok(Some(json!({
                            "applied": false,
                            "status": st_name,
                            "message": res.message,
                            "conflict": json_config_conflict(&c),
                        })));
                    }
                }
                Err(Problem::invalid(format!(
                    "config publish rejected ({st_name}): {}",
                    res.message
                )))
            }
            "mesh.config_sync" => {
                let (Some(_cfg), Some(kp)) = (self.mesh_config.as_ref(), self.known_peers.as_ref())
                else {
                    return Err(Problem::io("mesh config sync unavailable"));
                };
                let mut peer_addr = p_str_def(req, "peer_addr", "");
                if peer_addr.is_empty() {
                    peer_addr = p_str_def(req, "addr", "");
                }
                let mut peer_fp = p_str_def(req, "peer_fingerprint", "")
                    .trim()
                    .to_ascii_lowercase();
                if peer_fp.is_empty() {
                    peer_fp = p_str_def(req, "fingerprint", "").trim().to_ascii_lowercase();
                }
                let peer_id = p_str_def(req, "peer_id", "");
                let ns = p_str_def(req, "namespace", "");
                let force_resolve = p_bool_def(req, "force_resolve", false);

                if !peer_id.is_empty() {
                    let Some(p) = kp.find_peer(&peer_id).filter(|p| p.is_active()) else {
                        return Err(Problem::missing(format!(
                            "unknown or revoked mesh peer: {peer_id}"
                        )));
                    };
                    if peer_addr.is_empty() {
                        if let Some(ep) = p.endpoints.first() {
                            peer_addr = ep.clone();
                        }
                    }
                    if peer_fp.is_empty() {
                        peer_fp = p.fingerprint;
                    }
                } else if peer_addr.is_empty() && peer_fp.is_empty() {
                    for p in kp.list_peers(false) {
                        if p.is_active() {
                            if let Some(ep) = p.endpoints.first() {
                                peer_addr = ep.clone();
                                peer_fp = p.fingerprint;
                                break;
                            }
                        }
                    }
                } else if peer_fp.is_empty() {
                    for p in kp.list_peers(false) {
                        if p.is_active() && p.endpoints.iter().any(|e| e == &peer_addr) {
                            peer_fp = p.fingerprint;
                            break;
                        }
                    }
                } else if peer_addr.is_empty() {
                    if let Some(p) = kp.find_active_peer_by_fingerprint(&peer_fp) {
                        if let Some(ep) = p.endpoints.first() {
                            peer_addr = ep.clone();
                        }
                    }
                }
                if peer_addr.is_empty() || peer_fp.is_empty() {
                    return Err(Problem::invalid(
                        "mesh.config_sync requires a pinned peer (peer_addr & peer_fingerprint)",
                    ));
                }

                let namespaces: Vec<String> = if !ns.is_empty() {
                    if !is_allowed_config_namespace(&ns) {
                        return Err(Problem::invalid(format!("unknown config namespace: {ns}")));
                    }
                    vec![ns]
                } else {
                    ALLOWED_CONFIG_NAMESPACES
                        .iter()
                        .map(|s| (*s).to_string())
                        .collect()
                };
                let ident = self.host_identity.clone();
                self.start_mesh_async(
                    cfd,
                    client_id,
                    req_id.clone(),
                    method,
                    caller,
                    scope_text,
                    "config:sync",
                    move |cancel| {
                        let mut bundles = Vec::new();
                        for n in &namespaces {
                            bundles.push(mesh_client_pull_config(
                                &ident,
                                &peer_addr,
                                &peer_fp,
                                n,
                                5000,
                                Some(cancel.clone()),
                            )?);
                        }
                        Ok(MeshAsyncOutcome::ConfigPulled {
                            peer_addr,
                            peer_fp,
                            force_resolve,
                            bundles,
                        })
                    },
                )?;
                Ok(None)
            }
            "mesh.config_status" => {
                let Some(cfg) = self.mesh_config.as_ref() else {
                    return Err(Problem::io("mesh config store unavailable"));
                };
                if let Err(e) = cfg.reload_local_overrides() {
                    log_warn("mesh_config", &format!("reload local_overrides.json: {e}"));
                }
                Ok(Some(cfg.status_json()))
            }
            "mesh.config_rollback" => {
                let Some(cfg) = self.mesh_config.as_ref() else {
                    return Err(Problem::io("mesh config store unavailable"));
                };
                let ns = p_str(req, "namespace")?;
                *audit_target = format!("config:{ns}");
                cfg.rollback(&ns)?;
                let act = cfg.active_bundle(&ns);
                Ok(Some(json!({
                    "ok": true,
                    "namespace": ns,
                    "rolled_back": true,
                    "revision": act.as_ref().map(|b| b.revision).unwrap_or(0),
                    "sha256": act.map(|b| b.sha256).unwrap_or_default(),
                })))
            }
            _ => Err(Problem::new(
                ErrorCode::Version,
                format!("unknown method: {method}"),
            )),
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn start_mesh_async<F>(
        &mut self,
        cfd: RawFd,
        client_id: u64,
        req_id: Value,
        method: &str,
        caller: &CallerContext,
        scope_text: &str,
        target: &str,
        work: F,
    ) -> Result<(), Problem>
    where
        F: FnOnce(Arc<AtomicBool>) -> Result<MeshAsyncOutcome, Problem> + Send + 'static,
    {
        if self.mesh_call.is_some() {
            return Err(Problem::limit("mesh worker busy: another mesh operation is already in flight"));
        }
        let cancel = Arc::new(AtomicBool::new(false));
        let cancel_worker = cancel.clone();
        let (tx, rx) = mpsc::channel();
        let wakeup = self.wakeup_efd_raw();
        thread::spawn(move || {
            let res = work(cancel_worker);
            let _ = tx.send(res);
            signal_eventfd(wakeup);
        });
        self.mesh_call = Some(MeshAsyncCall {
            cfd,
            client_id,
            req_id,
            method: method.to_string(),
            caller: caller.clone(),
            scope_text: scope_text.to_string(),
            target: target.to_string(),
            cancel,
            rx,
        });
        Ok(())
    }

    pub(crate) fn poll_mesh_async(&mut self) {
        let Some(call) = self.mesh_call.as_ref() else {
            return;
        };
        let active = self.ws_v2.client_matches_id(call.cfd, call.client_id)
            && (call.caller.token_id.is_empty()
                || self.auth.is_token_active(&call.caller.token_id, wall_now_ms()));
        if !active {
            call.cancel.store(true, Ordering::Relaxed);
        }
        let outcome = match call.rx.try_recv() {
            Ok(res) => res,
            Err(mpsc::TryRecvError::Empty) => return,
            Err(mpsc::TryRecvError::Disconnected) => Err(Problem::io("mesh worker exited")),
        };
        let call = self.mesh_call.take().unwrap();
        let local_host = self.local_host.clone();

        if call.cancel.load(Ordering::Relaxed) {
            self.audit_ws(
                &call.caller,
                &local_host,
                &call.method,
                &call.scope_text,
                &call.target,
                "deny",
                "cancelled",
            );
            if active {
                self.ws_v2.send_client_json_if_id(
                    &self.ep,
                    call.cfd,
                    call.client_id,
                    &json_err_response(&call.req_id, "io", "mesh operation cancelled"),
                );
            }
            return;
        }

        let res: Result<Option<Value>, Problem> = (|| match outcome? {
            MeshAsyncOutcome::Join {
                reply,
                addr,
                scopes,
            } => {
                let kp = self
                    .known_peers
                    .as_ref()
                    .ok_or_else(|| Problem::io("mesh store unavailable"))?;
                let pinned = kp.pin_peer(
                    &reply.label,
                    &reply.pubkey_pem,
                    &[addr],
                    scopes,
                    wall_now_ms(),
                    &reply.peer_id,
                )?;
                self.audit_ws(
                    &call.caller,
                    &local_host,
                    &call.method,
                    &call.scope_text,
                    &format!("peer:{}", pinned.peer_id),
                    "allow",
                    "ok",
                );
                Ok(Some(json_peer_pin(&pinned)))
            }
            MeshAsyncOutcome::Ping(reply) => Ok(Some(json!({
                "ok": true,
                "peer_id": reply.peer_id,
                "label": reply.label,
                "fingerprint": reply.fingerprint,
            }))),
            MeshAsyncOutcome::PublishStaged {
                published,
                binary_path,
            } => {
                let canon = canonical_signed_manifest_json(&published);
                let now = self.recheck_release(&canon, true)?;
                let trust = self
                    .release_trust
                    .as_ref()
                    .ok_or_else(|| Problem::io("release store unavailable"))?;
                let cache = self
                    .release_cache
                    .as_ref()
                    .ok_or_else(|| Problem::io("release store unavailable"))?;
                trust.record_accepted(&published, now, "published")?;
                cache.make_available(&published)?;
                self.audit_ws(
                    &call.caller,
                    &local_host,
                    &call.method,
                    &call.scope_text,
                    &format!("release:{}", &published.sha256[..12]),
                    "allow",
                    "ok",
                );
                let payload = json!({
                    "ok": true,
                    "manifest": serde_json::from_str::<Value>(&canon).unwrap_or(Value::Null),
                    "binary_path": binary_path.to_string_lossy(),
                    "notified_peers": 0,
                });
                let peers = self
                    .known_peers
                    .as_ref()
                    .map(|kp| kp.list_peers(false))
                    .unwrap_or_default();
                if peers.is_empty() {
                    return Ok(Some(payload));
                }
                let ident = self.host_identity.clone();
                self.start_mesh_async(
                    call.cfd,
                    call.client_id,
                    call.req_id.clone(),
                    &call.method,
                    &call.caller,
                    &call.scope_text,
                    "release:announce",
                    move |cancel| {
                        let mut notified = 0usize;
                        for peer in &peers {
                            if cancel.load(Ordering::Relaxed) {
                                break;
                            }
                            if peer.is_active() {
                                if let Some(ep) = peer.endpoints.first() {
                                    if mesh_client_announce_release(
                                        &ident,
                                        ep,
                                        &peer.fingerprint,
                                        &canon,
                                        1000,
                                        Some(cancel.clone()),
                                    ) {
                                        notified += 1;
                                    }
                                }
                            }
                        }
                        Ok(MeshAsyncOutcome::PublishAnnounced { payload, notified })
                    },
                )?;
                Ok(None)
            }
            MeshAsyncOutcome::PublishAnnounced {
                mut payload,
                notified,
            } => {
                payload["notified_peers"] = json!(notified);
                Ok(Some(payload))
            }
            MeshAsyncOutcome::SyncNoRelease { mode, channel } => {
                self.audit_ws(
                    &call.caller,
                    &local_host,
                    &call.method,
                    &call.scope_text,
                    &call.target,
                    "allow",
                    "no_release",
                );
                Ok(Some(json!({
                    "status": "no_release",
                    "auto_update_mode": mode,
                    "channel": channel,
                })))
            }
            MeshAsyncOutcome::SyncPulled {
                pulled,
                addr,
                fp,
                mode,
                channel,
                want_apply,
            } => {
                let _ = self.recheck_release(&pulled.manifest_json, false)?;
                let state = self.state_dir.clone();
                self.start_mesh_async(
                    call.cfd,
                    call.client_id,
                    call.req_id.clone(),
                    &call.method,
                    &call.caller,
                    &call.scope_text,
                    "release:self_check",
                    move |cancel| {
                        let (ok, report, err) =
                            run_staged_self_check(&pulled.binary_path, &state, &cancel);
                        Ok(MeshAsyncOutcome::SyncSelfChecked {
                            pulled,
                            addr,
                            fp,
                            mode,
                            channel,
                            want_apply,
                            ok,
                            err,
                            report,
                        })
                    },
                )?;
                Ok(None)
            }
            MeshAsyncOutcome::SyncSelfChecked {
                pulled,
                addr,
                fp,
                mode,
                channel,
                want_apply,
                ok,
                err,
                report,
            } => {
                let wall = self.recheck_release(&pulled.manifest_json, false)?;
                let m = pulled
                    .manifest
                    .as_ref()
                    .ok_or_else(|| Problem::invalid("missing manifest"))?;
                let trust = self
                    .release_trust
                    .as_ref()
                    .ok_or_else(|| Problem::io("release store unavailable"))?;
                let cache = self
                    .release_cache
                    .as_ref()
                    .ok_or_else(|| Problem::io("release store unavailable"))?;
                if !ok {
                    let reason = if err.len() <= 960 && valid_utf8(err.as_bytes()) {
                        err
                    } else {
                        "invalid diagnostic".into()
                    };
                    let _ = trust.quarantine_sha256(
                        &m.sha256,
                        &format!("self_check_failed: {reason}"),
                        wall,
                        m.release_seq,
                        &m.version,
                    );
                    return Err(Problem::invalid(format!(
                        "staged candidate failed --self-check: {reason}"
                    )));
                }
                let status = if want_apply { "applying" } else { "staged" };
                trust.record_accepted(m, wall, status)?;
                cache.make_available(m)?;
                if want_apply {
                    let id = format!("seq{}-{}", m.release_seq, &m.sha256[..12]);
                    spawn_detached_updater_apply(
                        &pulled.binary_path,
                        &m.sha256,
                        &id,
                        &self.release_root,
                        &self.state_dir,
                        &self.socket_path,
                    )
                    .map_err(|e| Problem::io(format!("failed to spawn updater apply: {e}")))?;
                }
                self.audit_ws(
                    &call.caller,
                    &local_host,
                    &call.method,
                    &call.scope_text,
                    &format!("release:{}", &m.sha256[..12]),
                    "allow",
                    status,
                );
                Ok(Some(json!({
                    "status": status,
                    "auto_update_mode": mode,
                    "channel": channel,
                    "peer_addr": addr,
                    "peer_fingerprint": fp,
                    "manifest": serde_json::from_str::<Value>(&pulled.manifest_json).unwrap_or(Value::Null),
                    "staged_binary": pulled.binary_path.to_string_lossy(),
                    "already_cached": pulled.already_cached,
                    "self_check": report,
                    "updater_spawned": want_apply,
                })))
            }
            MeshAsyncOutcome::ConfigPulled {
                peer_addr,
                peer_fp,
                force_resolve,
                bundles,
            } => {
                let cfg = self
                    .mesh_config
                    .as_ref()
                    .ok_or_else(|| Problem::io("mesh config store unavailable"))?;
                cfg.reload_trusted_keys()?;
                let wall = wall_now_ms();
                let mut results = Vec::new();
                for pulled in &bundles {
                    if !pulled.has_bundle {
                        results.push(json!({
                            "namespace": pulled.ns,
                            "has_bundle": false,
                            "applied": false,
                            "status": "none",
                        }));
                        continue;
                    }
                    let res = cfg.verify_and_apply(&pulled.bundle_json, wall, force_resolve);
                    let st_name = config_apply_status_name(res.status);
                    self.audit_ws(
                        &call.caller,
                        &local_host,
                        &call.method,
                        &call.scope_text,
                        &format!("config:{}", pulled.ns),
                        if res.ok() { "allow" } else { "deny" },
                        st_name,
                    );
                    if !res.ok()
                        && res.status != ConfigApplyStatus::Conflict
                        && res.status != ConfigApplyStatus::StaleRevision
                        && bundles.len() == 1
                    {
                        return Err(Problem::invalid(format!(
                            "config sync rejected ({st_name}): {}",
                            res.message
                        )));
                    }
                    let mut item = json!({
                        "namespace": pulled.ns,
                        "has_bundle": true,
                        "applied": res.ok(),
                        "status": st_name,
                        "message": res.message,
                    });
                    if let Some(a) = res.applied {
                        item["revision"] = json!(a.revision);
                        item["sha256"] = json!(a.sha256);
                    }
                    if let Some(c) = res.conflict {
                        item["conflict"] = json_config_conflict(&c);
                    }
                    results.push(item);
                }
                let mut resp = json!({
                    "peer_addr": peer_addr,
                    "peer_fingerprint": peer_fp,
                    "results": results,
                });
                if bundles.len() == 1 {
                    if let Some(first) = resp["results"].as_array().and_then(|a| a.first()).cloned()
                    {
                        resp["namespace"] = first["namespace"].clone();
                        resp["has_bundle"] = first["has_bundle"].clone();
                        resp["applied"] = first["applied"].clone();
                        resp["status"] = first["status"].clone();
                        if !first["message"].is_null() {
                            resp["message"] = first["message"].clone();
                        }
                        if !first["revision"].is_null() {
                            resp["revision"] = first["revision"].clone();
                        }
                        if !first["sha256"].is_null() {
                            resp["sha256"] = first["sha256"].clone();
                        }
                        if !first["conflict"].is_null() {
                            resp["conflict"] = first["conflict"].clone();
                        }
                    }
                }
                Ok(Some(resp))
            }
        })();

        match res {
            Ok(Some(payload)) => {
                self.ws_v2.send_client_json_if_id(
                    &self.ep,
                    call.cfd,
                    call.client_id,
                    &json_ok_response(&call.req_id, payload),
                );
            }
            Ok(None) => {
                // Stage 2 async worker started
            }
            Err(e) => {
                self.audit_ws(
                    &call.caller,
                    &local_host,
                    &call.method,
                    &call.scope_text,
                    &call.target,
                    "deny",
                    "verification_failed",
                );
                self.ws_v2.send_client_json_if_id(
                    &self.ep,
                    call.cfd,
                    call.client_id,
                    &json_err_response(&call.req_id, map_problem_code(&e), &e.message),
                );
            }
        }
    }

    fn recheck_release(&self, manifest_json: &str, allow_same_seq: bool) -> Result<u64, Problem> {
        let trust = self
            .release_trust
            .as_ref()
            .ok_or_else(|| Problem::io("release store unavailable"))?;
        let keys = TrustedReleaseKeys::load_file(&self.trusted_release_keys_path)?;
        let now = wall_now_ms();
        let vr = trust.verify_manifest(
            manifest_json,
            &keys,
            &HostReleaseCaps::local_default(),
            now,
            allow_same_seq,
        );
        if !vr.ok {
            return Err(Problem::invalid(format!(
                "release verification failed: {}",
                vr.error
            )));
        }
        Ok(now)
    }
}

fn find_session_project_task(ws: &side2_proto::WorkspaceState, sid: SessionId) -> (String, String) {
    for t in &ws.tabs {
        for n in &t.nodes {
            if !n.is_split && n.session_id == sid {
                let project = ws
                    .spaces
                    .iter()
                    .find(|s| s.space_id == t.space_id)
                    .map(|s| s.name.clone())
                    .unwrap_or_default();
                let task = if !n.pane_name.is_empty() {
                    n.pane_name.clone()
                } else {
                    t.title.clone()
                };
                return (project, task);
            }
        }
    }
    (String::new(), String::new())
}

#[allow(dead_code)]
fn _keep_imports() {
    let _ = (allows_host, allows_space, WIRE_CAP_AGENT_V1);
}
