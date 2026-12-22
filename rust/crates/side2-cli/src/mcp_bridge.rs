//! Cold-start resilient MCP stdio bridge with reconnect, explicit `-32001`
//! in-flight disconnect errors (never replaying writes), `AuthenticateToken`,
//! and strict read-only peer failover (`tools/mcp_bridge.cpp`).

use std::collections::BTreeMap;
use std::ffi::CString;
use std::fs;
use std::io::{self, Write};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::path::{Path, PathBuf};

use serde_json::{json, Value};
use side2_core::{default_state, write_file_atomic_mode};
use side2_net::unix_io::{read_packet_blocking, send_packet_blocking, set_socket_timeouts};
use side2_proto::{
    AuthenticateToken, Hello, McpRequest, Message, Packet, Problem, RequestId, MAX_FRAME,
};
use side2_vt::{steady_now_ms, wall_now_ms};

use crate::ipc_client::connect_unix_local;

fn sanitize_profile(raw: &str) -> String {
    let mut out: String = raw
        .chars()
        .filter(|c| c.is_ascii_alphanumeric() || matches!(c, '-' | '_' | '.'))
        .collect();
    while out.starts_with('.') {
        out.remove(0);
    }
    if out.is_empty() {
        return "default".to_string();
    }
    out.truncate(64);
    out
}

fn emit_json(v: &Value) {
    let mut out = io::stdout().lock();
    let _ = writeln!(out, "{v}");
    let _ = out.flush();
}

fn emit_json_error(rpc_id: &Value, code: i32, message: &str) {
    emit_json(&json!({
        "jsonrpc": "2.0",
        "id": rpc_id,
        "error": { "code": code, "message": message },
    }));
}

fn build_local_initialize_result(params: &Value) -> Value {
    let mut version = "2025-06-18".to_string();
    if let Some(req) = params.get("protocolVersion").and_then(|v| v.as_str()) {
        if matches!(req, "2024-11-05" | "2025-03-26" | "2025-06-18") {
            version = req.to_string();
        }
    }
    json!({
        "protocolVersion": version,
        "serverInfo": { "name": "side2d", "version": "1" },
        "capabilities": {
            "tools": { "listChanged": true },
            "resources": {},
        }
    })
}

fn is_safe_readonly_failover_tool(name: &str) -> bool {
    matches!(
        name,
        "side2_list_terminals"
            | "side2_terminal_read"
            | "side2_list_spaces"
            | "side2_fleet_status"
    )
}

struct InFlight {
    rpc_id: Value,
    has_id: bool,
    method: String,
    internal: bool,
}

#[derive(Default)]
struct ParsedLine {
    valid_json: bool,
    has_id: bool,
    rpc_id: Value,
    method: String,
    params: Value,
    tool_name: String,
    tool_args: Value,
    host: String,
}

fn inspect_jsonrpc(line: &str) -> ParsedLine {
    let mut out = ParsedLine {
        params: json!({}),
        tool_args: json!({}),
        ..Default::default()
    };
    let Ok(v) = serde_json::from_str::<Value>(line) else {
        return out;
    };
    out.valid_json = true;
    let Some(obj) = v.as_object() else {
        return out;
    };
    if let Some(id) = obj.get("id") {
        out.has_id = true;
        out.rpc_id = id.clone();
    }
    if let Some(m) = obj.get("method").and_then(|x| x.as_str()) {
        out.method = m.to_string();
    }
    if let Some(p) = obj.get("params").filter(|x| x.is_object()) {
        out.params = p.clone();
    }
    if out.method == "tools/call" {
        if let Some(n) = out.params.get("name").and_then(|x| x.as_str()) {
            out.tool_name = n.to_string();
        }
        if let Some(a) = out.params.get("arguments").filter(|x| x.is_object()) {
            out.tool_args = a.clone();
            if let Some(h) = a.get("host").and_then(|x| x.as_str()) {
                out.host = h.trim().to_string();
            }
        }
    }
    out
}

#[derive(Clone, Default)]
struct CachedPeer {
    id: String,
    label: String,
    state: String,
    transport: String,
    active_target: String,
    ssh: String,
    rtt_ms: u32,
    terminal_count: u64,
    capabilities: u64,
}

#[derive(Clone, Default)]
struct PeerDirectoryCache {
    profile: String,
    local_host: String,
    daemon_id: String,
    updated_ms: u64,
    peers: Vec<CachedPeer>,
}

fn peers_cache_path(profile: &str) -> (PathBuf, bool) {
    if let Ok(env) = std::env::var("SIDE2_MCP_PEERS_FILE") {
        if !env.is_empty() {
            return (PathBuf::from(env), true);
        }
    }
    (
        default_state().join(format!("mcp_peers_{}.json", sanitize_profile(profile))),
        false,
    )
}

fn load_peer_cache(path: &Path) -> PeerDirectoryCache {
    let mut out = PeerDirectoryCache::default();
    let Ok(raw) = fs::read_to_string(path) else {
        return out;
    };
    let Ok(j) = serde_json::from_str::<Value>(&raw) else {
        return out;
    };
    let arr = if let Some(obj) = j.as_object() {
        out.profile = obj.get("profile").and_then(|v| v.as_str()).unwrap_or("").into();
        out.local_host = obj.get("local_host").and_then(|v| v.as_str()).unwrap_or("").into();
        out.daemon_id = obj.get("daemon_id").and_then(|v| v.as_str()).unwrap_or("").into();
        out.updated_ms = obj.get("updated_ms").and_then(|v| v.as_u64()).unwrap_or(0);
        obj.get("peers").and_then(|v| v.as_array())
    } else {
        j.as_array()
    };
    let Some(arr) = arr else {
        return out;
    };
    for item in arr {
        let Some(o) = item.as_object() else {
            continue;
        };
        let mut p = CachedPeer {
            id: o.get("id").and_then(|v| v.as_str()).unwrap_or("").into(),
            label: o.get("label").and_then(|v| v.as_str()).unwrap_or("").into(),
            state: o.get("state").and_then(|v| v.as_str()).unwrap_or("").into(),
            transport: o.get("transport").and_then(|v| v.as_str()).unwrap_or("").into(),
            active_target: o
                .get("active_target")
                .or_else(|| o.get("target"))
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .into(),
            ssh: o.get("ssh").and_then(|v| v.as_str()).unwrap_or("").into(),
            rtt_ms: o.get("rtt_ms").and_then(|v| v.as_u64()).unwrap_or(0) as u32,
            terminal_count: o.get("terminal_count").and_then(|v| v.as_u64()).unwrap_or(0),
            capabilities: o.get("capabilities").and_then(|v| v.as_u64()).unwrap_or(0),
        };
        if p.active_target.is_empty() {
            p.active_target = o.get("target").and_then(|v| v.as_str()).unwrap_or("").into();
        }
        if !p.id.is_empty() || !p.label.is_empty() {
            out.peers.push(p);
        }
    }
    out
}

fn save_peer_cache_atomic(path: &Path, cache: &PeerDirectoryCache) {
    let peers: Vec<Value> = cache
        .peers
        .iter()
        .map(|p| {
            json!({
                "id": p.id,
                "label": p.label,
                "state": p.state,
                "transport": p.transport,
                "active_target": p.active_target,
                "rtt_ms": p.rtt_ms,
                "terminal_count": p.terminal_count,
                "capabilities": p.capabilities,
            })
        })
        .collect();
    let root = json!({
        "profile": cache.profile,
        "local_host": cache.local_host,
        "daemon_id": cache.daemon_id,
        "updated_ms": cache.updated_ms,
        "peers": peers,
    });
    if let Ok(mut s) = serde_json::to_string_pretty(&root) {
        s.push('\n');
        let _ = write_file_atomic_mode(path, s.as_bytes(), 0o600);
    }
}

fn find_cached_peer(cache: &PeerDirectoryCache, host: &str) -> Option<CachedPeer> {
    let needle = host.trim().to_ascii_lowercase();
    if needle.is_empty() {
        return None;
    }
    if let Some(p) = cache.peers.iter().find(|p| p.id.to_ascii_lowercase() == needle) {
        return Some(p.clone());
    }
    cache
        .peers
        .iter()
        .find(|p| !p.label.is_empty() && p.label.to_ascii_lowercase() == needle)
        .cloned()
}

fn valid_ssh_target(target: &str) -> bool {
    !target.is_empty()
        && target.len() <= 255
        && !target.starts_with('-')
        && target.bytes().all(|b| b > 0x20 && b != 0x7f)
}

struct PeerConn {
    fd: OwnedFd,
    child_pid: libc::pid_t,
}

impl Drop for PeerConn {
    fn drop(&mut self) {
        if self.child_pid > 0 {
            let mut status: libc::c_int = 0;
            if unsafe { libc::waitpid(self.child_pid, &mut status, libc::WNOHANG) } == 0 {
                unsafe {
                    libc::kill(self.child_pid, libc::SIGTERM);
                }
                for _ in 0..20 {
                    if unsafe { libc::waitpid(self.child_pid, &mut status, libc::WNOHANG) } != 0 {
                        return;
                    }
                    std::thread::sleep(std::time::Duration::from_millis(10));
                }
                unsafe {
                    libc::kill(self.child_pid, libc::SIGKILL);
                    libc::waitpid(self.child_pid, &mut status, 0);
                }
            }
        }
    }
}

fn open_peer_connection(peer: &CachedPeer) -> Result<PeerConn, String> {
    let target = if !peer.active_target.is_empty() {
        &peer.active_target
    } else {
        &peer.ssh
    };
    if target.is_empty() {
        return Err(format!("peer '{}' has no cached endpoint", peer.id));
    }
    if let Some(sock_path) = target.strip_prefix("unix://") {
        if sock_path.is_empty() {
            return Err(format!("empty unix:// socket path for peer '{}'", peer.id));
        }
        let fd = connect_unix_local(Path::new(sock_path), 3000).map_err(|e| e.message)?;
        return Ok(PeerConn { fd, child_pid: -1 });
    }
    if !valid_ssh_target(target) {
        return Err(format!("invalid SSH target for peer '{}'", peer.id));
    }
    let mut sv = [-1i32; 2];
    if unsafe {
        libc::socketpair(
            libc::AF_UNIX,
            libc::SOCK_STREAM | libc::SOCK_CLOEXEC,
            0,
            sv.as_mut_ptr(),
        )
    } != 0
    {
        return Err("socketpair failed for SSH peer failover".into());
    }
    let parent_fd = unsafe { OwnedFd::from_raw_fd(sv[0]) };
    let child_fd = unsafe { OwnedFd::from_raw_fd(sv[1]) };
    let target_c = CString::new(target.as_str()).map_err(|_| "invalid target")?;
    let remote_cmd = CString::new(
        "sh -lc 'if command -v side2d >/dev/null 2>&1; then exec side2d connect; else exec side2ctl connect; fi'",
    )
    .unwrap();
    let argv_c = [
        CString::new("ssh").unwrap(),
        CString::new("-o").unwrap(),
        CString::new("BatchMode=yes").unwrap(),
        CString::new("-o").unwrap(),
        CString::new("ConnectTimeout=3").unwrap(),
        CString::new("-o").unwrap(),
        CString::new("ServerAliveInterval=5").unwrap(),
        CString::new("-o").unwrap(),
        CString::new("ServerAliveCountMax=2").unwrap(),
        CString::new("--").unwrap(),
        target_c,
        remote_cmd,
    ];
    let mut ptrs: Vec<*const libc::c_char> = argv_c.iter().map(|s| s.as_ptr()).collect();
    ptrs.push(std::ptr::null());

    let pid = unsafe { libc::fork() };
    if pid < 0 {
        return Err("fork failed for SSH peer failover".into());
    }
    if pid == 0 {
        unsafe {
            let _ = libc::dup2(child_fd.as_raw_fd(), 0);
            let _ = libc::dup2(child_fd.as_raw_fd(), 1);
            let devnull = libc::open(c"/dev/null".as_ptr(), libc::O_WRONLY);
            if devnull >= 0 {
                let _ = libc::dup2(devnull, 2);
                libc::close(devnull);
            }
            for fd in 0..=1 {
                let fl = libc::fcntl(fd, libc::F_GETFD);
                if fl >= 0 {
                    libc::fcntl(fd, libc::F_SETFD, fl & !libc::FD_CLOEXEC);
                }
            }
            libc::execvp(ptrs[0], ptrs.as_ptr());
            libc::_exit(127);
        }
    }
    drop(child_fd);
    set_socket_timeouts(parent_fd.as_raw_fd(), 5000);
    Ok(PeerConn {
        fd: parent_fd,
        child_pid: pid,
    })
}

fn sync_call_fd(fd: i32, seq: &mut u64, msg: Message, timeout_ms: u64) -> Result<Message, String> {
    *seq += 1;
    let rid = RequestId(*seq);
    let dl = steady_now_ms().saturating_add(timeout_ms);
    send_packet_blocking(
        fd,
        &Packet {
            request_id: rid,
            message: msg,
        },
        dl,
    )
    .map_err(|e| e.message)?;
    loop {
        let pkt = read_packet_blocking(fd, dl).map_err(|e| e.message)?;
        if pkt.request_id != rid {
            continue;
        }
        if let Message::ErrorResponse(e) = pkt.message {
            return Err(e.message);
        }
        return Ok(pkt.message);
    }
}

fn execute_readonly_peer_failover(
    meta: &ParsedLine,
    peer: &CachedPeer,
    hello_version: u16,
    client_name: &str,
    cached_initialize: &str,
    cached_initialized: &str,
) -> Result<(), String> {
    let conn = open_peer_connection(peer)?;
    let fd = conn.fd.as_raw_fd();
    let mut seq = 0u64;
    let w = sync_call_fd(
        fd,
        &mut seq,
        Message::Hello(Hello {
            version: hello_version,
            client_name: client_name.to_string(),
        }),
        4000,
    )?;
    if !matches!(w, Message::Welcome(_)) {
        return Err("unexpected peer Welcome".into());
    }
    let init_wire = if !cached_initialize.is_empty() {
        cached_initialize.to_string()
    } else {
        json!({
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {
                "protocolVersion": "2025-06-18",
                "capabilities": {},
                "clientInfo": {"name": "side2-mcp-failover", "version": "1"}
            }
        })
        .to_string()
    };
    let init_resp = sync_call_fd(fd, &mut seq, Message::McpRequest(McpRequest { json: init_wire }), 4000)?;
    if !matches!(init_resp, Message::McpResponse(_)) {
        return Err("unexpected peer reply to MCP initialize".into());
    }
    let inited_wire = if !cached_initialized.is_empty() {
        cached_initialized.to_string()
    } else {
        json!({
            "jsonrpc": "2.0",
            "method": "notifications/initialized",
            "params": {}
        })
        .to_string()
    };
    let _ = sync_call_fd(fd, &mut seq, Message::McpRequest(McpRequest { json: inited_wire }), 4000);

    let mut fwd_args = meta.tool_args.clone();
    if let Some(obj) = fwd_args.as_object_mut() {
        obj.remove("host");
    }
    let fwd_req = json!({
        "jsonrpc": "2.0",
        "id": 1,
        "method": "tools/call",
        "params": { "name": meta.tool_name, "arguments": fwd_args },
    });
    let call_resp = sync_call_fd(
        fd,
        &mut seq,
        Message::McpRequest(McpRequest {
            json: fwd_req.to_string(),
        }),
        5000,
    )?;
    let Message::McpResponse(mr) = call_resp else {
        return Err("unexpected peer response to failover call".into());
    };
    let mut parsed: Value = serde_json::from_str(&mr.json).map_err(|e| e.to_string())?;
    parsed["id"] = meta.rpc_id.clone();
    let resolved_id = if !peer.id.is_empty() {
        peer.id.clone()
    } else {
        meta.host.clone()
    };
    if let Some(res) = parsed.get_mut("result").and_then(|v| v.as_object_mut()) {
        if let Some(sc) = res
            .get_mut("structuredContent")
            .and_then(|v| v.as_object_mut())
        {
            sc.insert("host".into(), json!(resolved_id));
            let sc_str = Value::Object(sc.clone()).to_string();
            if let Some(first) = res
                .get_mut("content")
                .and_then(|v| v.as_array_mut())
                .and_then(|a| a.first_mut())
                .and_then(|c| c.as_object_mut())
            {
                if first.get("type").and_then(|v| v.as_str()) == Some("text") {
                    first.insert("text".into(), json!(sc_str));
                }
            }
        }
    }
    emit_json(&parsed);
    Ok(())
}

fn read_token_file_secret(path: &Path) -> Result<String, String> {
    let raw = fs::read_to_string(path).map_err(|e| format!("cannot open token file {}: {e}", path.display()))?;
    if raw.len() > 4096 {
        return Err("token file exceeds 4096 bytes".into());
    }
    let secret = raw.trim().to_string();
    if secret.is_empty() {
        return Err(format!("token file is empty: {}", path.display()));
    }
    Ok(secret)
}

pub fn run_mcp_bridge(
    mut sock: Option<OwnedFd>,
    socket_path: PathBuf,
    hello_version: u16,
    client_name: String,
    profile_raw: String,
    token_file: Option<PathBuf>,
) -> i32 {
    unsafe {
        libc::signal(libc::SIGPIPE, libc::SIG_IGN);
    }
    let profile = sanitize_profile(&profile_raw);
    let (peers_path, peers_env_override) = peers_cache_path(&profile);
    let mut peer_cache = load_peer_cache(&peers_path);
    peer_cache.profile = profile.clone();

    let mut seq = 10u64;
    let mut input = Vec::<u8>::new();
    let mut eof = false;
    let mut last_auth_error = String::new();
    let mut in_flight: BTreeMap<u64, InFlight> = BTreeMap::new();
    let mut cached_initialize = String::new();
    let mut cached_initialized = String::new();
    let mut client_initialized = false;

    let mut backoff_ms = 50u64;
    let mut next_reconnect_ms = if sock.is_none() {
        steady_now_ms().saturating_add(backoff_ms)
    } else {
        0
    };
    let mut next_peer_refresh_ms = if sock.is_some() { steady_now_ms() } else { 0 };
    let mut peer_refresh_in_flight = false;
    const PEER_REFRESH_INTERVAL_MS: u64 = 30_000;

    let has_client_in_flight = |map: &BTreeMap<u64, InFlight>| map.values().any(|r| !r.internal);

    let handle_disconnect = |sock: &mut Option<OwnedFd>,
                             in_flight: &mut BTreeMap<u64, InFlight>,
                             peer_refresh_in_flight: &mut bool,
                             backoff_ms: &mut u64,
                             next_reconnect_ms: &mut u64,
                             eof: bool,
                             reason: &str|
     -> bool {
        *sock = None;
        *peer_refresh_in_flight = false;
        for (_, req) in std::mem::take(in_flight) {
            if req.internal || !req.has_id {
                continue;
            }
            let label = if req.method.is_empty() {
                "request"
            } else {
                &req.method
            };
            emit_json_error(
                &req.rpc_id,
                -32001,
                &format!(
                    "side2d disconnected while '{label}' was in flight ({reason}); outcome unknown — not replayed"
                ),
            );
        }
        if eof {
            return true;
        }
        *backoff_ms = 50;
        *next_reconnect_ms = steady_now_ms().saturating_add(*backoff_ms);
        false
    };

    let try_reconnect = |sock: &mut Option<OwnedFd>,
                         seq: &mut u64,
                         backoff_ms: &mut u64,
                         next_reconnect_ms: &mut u64,
                         next_peer_refresh_ms: &mut u64,
                         peer_refresh_in_flight: &mut bool,
                         last_auth_error: &mut String,
                         cached_initialize: &str,
                         cached_initialized: &str,
                         client_initialized: bool|
     -> bool {
        if socket_path.as_os_str().is_empty() {
            return false;
        }
        let res: Result<(OwnedFd, u64), String> = (|| {
            let next = connect_unix_local(&socket_path, 2000).map_err(|e| e.message)?;
            let fd = next.as_raw_fd();
            let mut lseq = 0u64;
            let w = sync_call_fd(
                fd,
                &mut lseq,
                Message::Hello(Hello {
                    version: hello_version,
                    client_name: client_name.clone(),
                }),
                2000,
            )?;
            if !matches!(w, Message::Welcome(_)) {
                return Err("unexpected Welcome".into());
            }
            if let Some(tf) = token_file.as_ref() {
                let secret = read_token_file_secret(tf)?;
                let rep = sync_call_fd(
                    fd,
                    &mut lseq,
                    Message::AuthenticateToken(AuthenticateToken { token: secret }),
                    2000,
                )?;
                if !matches!(rep, Message::Ack(_)) {
                    return Err("unexpected reply to AuthenticateToken".into());
                }
            }
            if !cached_initialize.is_empty() {
                let rep = sync_call_fd(
                    fd,
                    &mut lseq,
                    Message::McpRequest(McpRequest {
                        json: cached_initialize.to_string(),
                    }),
                    2000,
                )?;
                if !matches!(rep, Message::McpResponse(_)) {
                    return Err("unexpected reply to MCP initialize".into());
                }
            }
            if !cached_initialized.is_empty() {
                let _ = sync_call_fd(
                    fd,
                    &mut lseq,
                    Message::McpRequest(McpRequest {
                        json: cached_initialized.to_string(),
                    }),
                    2000,
                );
            }
            set_socket_timeouts(fd, 0);
            Ok((next, lseq))
        })();

        match res {
            Ok((next, lseq)) => {
                *last_auth_error = String::new();
                *sock = Some(next);
                *seq = lseq;
                *backoff_ms = 50;
                *next_reconnect_ms = 0;
                *next_peer_refresh_ms = steady_now_ms();
                *peer_refresh_in_flight = false;
                if client_initialized {
                    emit_json(&json!({
                        "jsonrpc": "2.0",
                        "method": "notifications/tools/list_changed"
                    }));
                }
                true
            }
            Err(msg) => {
                if token_file.is_some()
                    && (msg.contains("token")
                        || msg.contains("revoked")
                        || msg.contains("AuthenticateToken"))
                {
                    *last_auth_error = msg;
                }
                *backoff_ms = (*backoff_ms * 2).min(500);
                *next_reconnect_ms = steady_now_ms().saturating_add(*backoff_ms);
                false
            }
        }
    };

    loop {
        let mut timeout_ms: i32 = -1;
        let now = steady_now_ms();
        if sock.is_none() {
            if eof {
                return 0;
            }
            if now >= next_reconnect_ms {
                if !try_reconnect(
                    &mut sock,
                    &mut seq,
                    &mut backoff_ms,
                    &mut next_reconnect_ms,
                    &mut next_peer_refresh_ms,
                    &mut peer_refresh_in_flight,
                    &mut last_auth_error,
                    &cached_initialize,
                    &cached_initialized,
                    client_initialized,
                ) {
                    let rem = next_reconnect_ms.saturating_sub(steady_now_ms()).max(50);
                    timeout_ms = rem.min(500) as i32;
                }
            } else {
                timeout_ms = next_reconnect_ms.saturating_sub(now).min(500) as i32;
            }
        } else if !eof {
            if !peer_refresh_in_flight && now >= next_peer_refresh_ms {
                seq += 1;
                let rid = seq;
                let req = json!({
                    "jsonrpc": "2.0",
                    "id": rid,
                    "method": "tools/call",
                    "params": { "name": "side2_fleet_status", "arguments": {} }
                });
                in_flight.insert(
                    rid,
                    InFlight {
                        rpc_id: Value::Null,
                        has_id: false,
                        method: "side2_fleet_status".into(),
                        internal: true,
                    },
                );
                peer_refresh_in_flight = true;
                next_peer_refresh_ms = now.saturating_add(PEER_REFRESH_INTERVAL_MS);
                if let Some(s) = sock.as_ref() {
                    if let Err(e) = send_packet_blocking(
                        s.as_raw_fd(),
                        &Packet {
                            request_id: RequestId(rid),
                            message: Message::McpRequest(McpRequest {
                                json: req.to_string(),
                            }),
                        },
                        0,
                    ) {
                        if handle_disconnect(
                            &mut sock,
                            &mut in_flight,
                            &mut peer_refresh_in_flight,
                            &mut backoff_ms,
                            &mut next_reconnect_ms,
                            eof,
                            &e.message,
                        ) {
                            return 0;
                        }
                    }
                }
            }
            if sock.is_some() && next_peer_refresh_ms > now {
                timeout_ms = next_peer_refresh_ms.saturating_sub(now).min(5000) as i32;
            }
        }

        let mut pfds = [
            libc::pollfd {
                fd: if eof { -1 } else { libc::STDIN_FILENO },
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: sock.as_ref().map(|s| s.as_raw_fd()).unwrap_or(-1),
                events: libc::POLLIN,
                revents: 0,
            },
        ];
        let ready = unsafe { libc::poll(pfds.as_mut_ptr(), 2, timeout_ms) };
        if ready < 0 {
            if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            return 1;
        }

        if let Some(sfd) = sock.as_ref().map(|s| s.as_raw_fd()) {
            if (pfds[1].revents & libc::POLLIN) != 0 {
                let mut peek_b = 0u8;
                let peek = unsafe {
                    libc::recv(
                        sfd,
                        (&mut peek_b as *mut u8).cast::<libc::c_void>(),
                        1,
                        libc::MSG_PEEK,
                    )
                };
                let peek_err = if peek < 0 {
                    io::Error::last_os_error().raw_os_error().unwrap_or(0)
                } else {
                    0
                };
                if peek == 0 || (peek < 0 && peek_err != libc::EINTR && peek_err != libc::EAGAIN) {
                    if handle_disconnect(
                        &mut sock,
                        &mut in_flight,
                        &mut peer_refresh_in_flight,
                        &mut backoff_ms,
                        &mut next_reconnect_ms,
                        eof,
                        "daemon closed socket",
                    ) {
                        return 0;
                    }
                } else if peek > 0 {
                    match read_packet_blocking(sfd, 0) {
                        Ok(pkt) => {
                            let req = if pkt.request_id.0 != 0 {
                                in_flight.remove(&pkt.request_id.0)
                            } else {
                                None
                            };
                            if req.as_ref().is_some_and(|r| r.internal) {
                                peer_refresh_in_flight = false;
                                if let Message::McpResponse(r) = pkt.message {
                                    apply_directory_snapshot(
                                        &r.json,
                                        &profile,
                                        &peers_path,
                                        peers_env_override,
                                        &mut peer_cache,
                                    );
                                }
                            } else {
                                match pkt.message {
                                    Message::McpResponse(r) => {
                                        if req.as_ref().is_some_and(|x| x.method == "initialize") {
                                            client_initialized = true;
                                        }
                                        let mut out = io::stdout().lock();
                                        let _ = writeln!(out, "{}", r.json);
                                        let _ = out.flush();
                                    }
                                    Message::McpNotification(n) => {
                                        let mut out = io::stdout().lock();
                                        let _ = writeln!(out, "{}", n.json);
                                        let _ = out.flush();
                                    }
                                    Message::ErrorResponse(e) => {
                                        if let Some(r) = req {
                                            if r.has_id {
                                                emit_json_error(&r.rpc_id, -32000, &e.message);
                                            }
                                        }
                                    }
                                    _ => {}
                                }
                            }
                            if eof && !has_client_in_flight(&in_flight) {
                                return 0;
                            }
                        }
                        Err(e) => {
                            if handle_disconnect(
                                &mut sock,
                                &mut in_flight,
                                &mut peer_refresh_in_flight,
                                &mut backoff_ms,
                                &mut next_reconnect_ms,
                                eof,
                                &e.message,
                            ) {
                                return 0;
                            }
                        }
                    }
                }
            } else if (pfds[1].revents & (libc::POLLHUP | libc::POLLERR)) != 0 {
                if handle_disconnect(
                    &mut sock,
                    &mut in_flight,
                    &mut peer_refresh_in_flight,
                    &mut backoff_ms,
                    &mut next_reconnect_ms,
                    eof,
                    "daemon socket hangup",
                ) {
                    return 0;
                }
            }
        }

        if !eof && (pfds[0].revents & (libc::POLLIN | libc::POLLHUP)) != 0 {
            let mut bytes = [0u8; 32768];
            let n = unsafe {
                libc::read(
                    libc::STDIN_FILENO,
                    bytes.as_mut_ptr().cast::<libc::c_void>(),
                    bytes.len(),
                )
            };
            if n < 0 {
                if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                return 1;
            }
            if n == 0 {
                eof = true;
                if let Some(s) = sock.as_ref() {
                    unsafe {
                        libc::shutdown(s.as_raw_fd(), libc::SHUT_WR);
                    }
                }
                if sock.is_none() || !has_client_in_flight(&in_flight) {
                    return 0;
                }
                continue;
            }
            input.extend_from_slice(&bytes[..n as usize]);
            let mut at = 0usize;
            while let Some(rel) = input[at..].iter().position(|&b| b == b'\n') {
                let end = at + rel;
                if end > at {
                    let mut line = String::from_utf8_lossy(&input[at..end]).into_owned();
                    if line.ends_with('\r') {
                        line.pop();
                    }
                    if !line.is_empty() {
                        let meta = inspect_jsonrpc(&line);
                        if meta.method == "initialize" {
                            cached_initialize = line.clone();
                        } else if meta.method == "notifications/initialized" {
                            cached_initialized = line.clone();
                            client_initialized = true;
                        }

                        if sock.is_none() {
                            try_reconnect(
                                &mut sock,
                                &mut seq,
                                &mut backoff_ms,
                                &mut next_reconnect_ms,
                                &mut next_peer_refresh_ms,
                                &mut peer_refresh_in_flight,
                                &mut last_auth_error,
                                &cached_initialize,
                                &cached_initialized,
                                client_initialized,
                            );
                        }

                        if sock.is_none() {
                            if meta.method == "initialize" && meta.has_id {
                                client_initialized = true;
                                emit_json(&json!({
                                    "jsonrpc": "2.0",
                                    "id": meta.rpc_id,
                                    "result": build_local_initialize_result(&meta.params),
                                }));
                            } else if meta.method == "notifications/initialized" && !meta.has_id {
                                client_initialized = true;
                            } else if meta.method == "ping" && meta.has_id {
                                emit_json(&json!({
                                    "jsonrpc": "2.0",
                                    "id": meta.rpc_id,
                                    "result": {},
                                }));
                            } else if !meta.valid_json {
                                emit_json_error(&Value::Null, -32700, "Parse error");
                            } else if meta.has_id && !last_auth_error.is_empty() {
                                emit_json_error(
                                    &meta.rpc_id,
                                    -32001,
                                    &format!(
                                        "permission_denied: token authentication failed ({last_auth_error})"
                                    ),
                                );
                            } else if meta.has_id {
                                if token_file.is_none()
                                    && meta.method == "tools/call"
                                    && !meta.host.is_empty()
                                    && is_safe_readonly_failover_tool(&meta.tool_name)
                                {
                                    let disk = load_peer_cache(&peers_path);
                                    let target_peer = find_cached_peer(&disk, &meta.host)
                                        .or_else(|| find_cached_peer(&peer_cache, &meta.host));
                                    if let Some(peer) = target_peer {
                                        if let Err(e) = execute_readonly_peer_failover(
                                            &meta,
                                            &peer,
                                            hello_version,
                                            &client_name,
                                            &cached_initialize,
                                            &cached_initialized,
                                        ) {
                                            emit_json_error(
                                                &meta.rpc_id,
                                                -32001,
                                                &format!(
                                                    "local side2d unavailable and read-only failover to peer '{}' failed (not retried): {e}",
                                                    meta.host
                                                ),
                                            );
                                        }
                                    } else {
                                        emit_json_error(
                                            &meta.rpc_id,
                                            -32001,
                                            &format!(
                                                "local side2d unavailable and peer '{}' not found in cached MCP peer directory",
                                                meta.host
                                            ),
                                        );
                                    }
                                } else if meta.method == "tools/call" && !meta.tool_name.is_empty()
                                {
                                    let reason = if meta.host.is_empty() {
                                        "local/untargeted calls cannot fail over".to_string()
                                    } else {
                                        format!(
                                            "mutating or non-allowlisted tool '{}' cannot fail over",
                                            meta.tool_name
                                        )
                                    };
                                    emit_json_error(
                                        &meta.rpc_id,
                                        -32001,
                                        &format!(
                                            "local side2d is unavailable ({reason}); request was not sent"
                                        ),
                                    );
                                } else {
                                    let label = if meta.method.is_empty() {
                                        "request"
                                    } else {
                                        &meta.method
                                    };
                                    emit_json_error(
                                        &meta.rpc_id,
                                        -32001,
                                        &format!(
                                            "local side2d is unavailable (reconnecting); '{label}' cannot fail over and was not sent"
                                        ),
                                    );
                                }
                            }
                        } else if let Some(s) = sock.as_ref() {
                            seq += 1;
                            let rid = seq;
                            in_flight.insert(
                                rid,
                                InFlight {
                                    rpc_id: meta.rpc_id,
                                    has_id: meta.has_id,
                                    method: meta.method,
                                    internal: false,
                                },
                            );
                            if let Err(e) = send_packet_blocking(
                                s.as_raw_fd(),
                                &Packet {
                                    request_id: RequestId(rid),
                                    message: Message::McpRequest(McpRequest { json: line }),
                                },
                                0,
                            ) {
                                if handle_disconnect(
                                    &mut sock,
                                    &mut in_flight,
                                    &mut peer_refresh_in_flight,
                                    &mut backoff_ms,
                                    &mut next_reconnect_ms,
                                    eof,
                                    &e.message,
                                ) {
                                    return 0;
                                }
                            }
                        }
                    }
                }
                at = end + 1;
            }
            input.drain(..at);
            if input.len() > MAX_FRAME - 64 {
                eprintln!("MCP input exceeds frame limit");
                return 1;
            }
        }
    }
}

fn apply_directory_snapshot(
    json_wire: &str,
    profile: &str,
    peers_path: &Path,
    peers_env_override: bool,
    peer_cache: &mut PeerDirectoryCache,
) {
    let Ok(parsed) = serde_json::from_str::<Value>(json_wire) else {
        return;
    };
    let Some(res) = parsed.get("result").and_then(|v| v.as_object()) else {
        return;
    };
    if res.get("isError").and_then(|v| v.as_bool()).unwrap_or(false) {
        return;
    }
    let Some(sc) = res.get("structuredContent").and_then(|v| v.as_object()) else {
        return;
    };
    let mut next = PeerDirectoryCache {
        profile: profile.to_string(),
        local_host: sc
            .get("local_host")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .into(),
        daemon_id: sc
            .get("daemon_id")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .into(),
        updated_ms: wall_now_ms(),
        peers: Vec::new(),
    };
    if let Some(arr) = sc.get("peers").and_then(|v| v.as_array()) {
        for item in arr {
            let Some(o) = item.as_object() else {
                continue;
            };
            let p = CachedPeer {
                id: o.get("id").and_then(|v| v.as_str()).unwrap_or("").into(),
                label: o.get("label").and_then(|v| v.as_str()).unwrap_or("").into(),
                state: o.get("state").and_then(|v| v.as_str()).unwrap_or("").into(),
                transport: o.get("transport").and_then(|v| v.as_str()).unwrap_or("").into(),
                active_target: o
                    .get("active_target")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .into(),
                ssh: String::new(),
                rtt_ms: o.get("rtt_ms").and_then(|v| v.as_u64()).unwrap_or(0) as u32,
                terminal_count: o.get("terminal_count").and_then(|v| v.as_u64()).unwrap_or(0),
                capabilities: o.get("capabilities").and_then(|v| v.as_u64()).unwrap_or(0),
            };
            if !p.id.is_empty() || !p.label.is_empty() {
                next.peers.push(p);
            }
        }
    }
    if peers_env_override && next.peers.is_empty() && peers_path.exists() {
        *peer_cache = load_peer_cache(peers_path);
        return;
    }
    *peer_cache = next;
    save_peer_cache_atomic(peers_path, peer_cache);
}

#[allow(dead_code)]
fn _keep_problem(_: Problem) {}
