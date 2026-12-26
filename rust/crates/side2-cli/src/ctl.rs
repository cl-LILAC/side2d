//! `side2ctl` CLI subcommand dispatcher (`tools/side2ctl.cpp`).

mod nanocoder;

use std::collections::BTreeMap;
use std::fs;
use std::io::{self, Read};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::MetadataExt;
use std::path::{Path, PathBuf};

use rand::RngCore;
use serde_json::{json, Value};
use side2_core::{
    bundle_to_json, current_abi_floor, current_holder_protocol_rev, current_release_git_sha,
    current_state_schema_version, current_target_arch, current_target_os, default_socket,
    flatten_tab_nodes, generate_release_keypair, hash_file_streaming, parse_json_strict,
    sign_config_bundle, sign_release_binary, verify_manifest_stateless, HostReleaseCaps,
    MeshConfigBundle, ReleaseSignParams, TrustedReleaseKeys, MAX_RELEASE_BINARY_BYTES,
};
use side2_crypto::{hex_encode, random_bytes};
use side2_proto::{
    AgentReport, AgentState, AgentStatusList, AgentTurnReport, AuthenticateToken, BufferOpen,
    ClientNegotiate, FleetPeerReconnect, FleetPeerState, FleetPeersList, Hello, KeepSpec, Label,
    Message, PaneKind, Problem, Row, SessionId, SpaceCreate, SpaceDelete, SpaceId, SplitNode,
    TabAddShellIfRevision, TabClose, TabCloseIfRevision, TabCreate, TabId, TabSelect, TabUpdate,
    TabUpdateIfRevision, TerminalAttach, TerminalClose, TerminalCreate, TerminalInputBytes,
    TerminalList, TerminalRename, TerminalScrollbackRead, TerminalSessionRegister, WorkspaceGet,
    PROTOCOL_VERSION, WIRE_CAP_AGENT_V1, WIRE_CAP_TAB_UPDATE_IF_REVISION, WIRE_CAP_WORKSPACE_EDITS,
    WIRE_V5_SERVER_REVISION,
};
use side2_vt::{steady_now_ms, wall_now_ms};

use crate::ipc_client::{
    connect_unix_local, derive_ws_unix_path, stdio_connect_bridge, ws_v2_call, IpcClient,
};
use crate::mcp_bridge::run_mcp_bridge;
use crate::updater::run_updater_main;

fn usage_text() -> &'static str {
    "side2ctl [--socket PATH] [--ws-socket PATH] <command> [args...]\n\
  status | connect | activity\n\
  mcp [--profile NAME] [--token-file PATH]\n\
  term-list | term-new [program args...] | term-rename <id> [name]\n\
  buf-list | buf-open [path]\n\
  space ls | space new <name> [--cwd DIR] [--label k=v] | space rm <id>\n\
  tab ls [--space ID] | tab new [--space ID] [--title T] [--cwd DIR] [--cmd ...] | tab close <id>\n\
  shell add --tab ID [--name NAME] [--cwd DIR] [--cmd ...] | shell ls [--tab ID] | shell rename <id> [name] | shell close <id>\n\
  run [--space ID] [--cwd DIR] [--title T] [--label k=v] [--keep] [--bg] <cmd...>\n\
  read <session_id> [--lines N]\n\
  send [--safe] [--force] <session_id> <text> | interrupt <session_id>\n\
  report-agent <session_id|env> --state <working|idle|blocked|unknown|exited> [--source S] [--detail D] [--harness H] [--external-id ID | --external-id-from-hook] [--seq N] [--round-id ID [--outcome completed|failed|cancelled]]\n\
  wait <session_id> [--timeout SEC]\n\
  hook-install <claude|codex|agy|nanocoder> [--dry-run] [--config-path PATH]\n\
  mcp-install <claude|codex|agy|nanocoder> [--profile NAME] [--dry-run] [--config-path PATH]\n\
  register-session <session_id> --harness <name> --external-id <id> [--cwd DIR]\n\
  doctor [--json] [--ws-socket PATH]\n\
  stats [--json] [--ws-socket PATH]\n\
  recover-sessions [--status] [--session <id>] [--json]\n\
  fleet [list [--json] | reconnect <id>]\n\
  token issue <label> --scopes <csv> [--space <name-or-id>] [--session <id>] [--host <id>] [--ttl <dur>] [--v1-only] [--json]\n\
  token list [--json] | token revoke <token_id> [--json]\n\
  mesh identity [--json] | mesh list [--json] | mesh revoke <peer_id_or_fp>\n\
  mesh invite --label <name> [--scopes <csv>] [--ttl <dur>] [--addr <host:port>] [--json]\n\
  mesh join [<uri>] [--invite-file <path>] [--label <name>] [--scopes <csv>] [--json]\n\
  mesh ping <peer_id_or_fp> [--addr <host:port>] [--fp <hex>] [--json]\n\
  mesh publish-release <binary_path> <manifest_path> [--json]\n\
  mesh sync-release [--peer <addr>] [--fp <hex>] [--channel <ch>] [--apply] [--json]\n\
  mesh update-status [--json]\n\
  mesh config-publish <bundle.json> [--force] [--json]\n\
  mesh config-sync [--peer <addr>] [--fp <hex>] [--ns <namespace>] [--force] [--json]\n\
  mesh config-status [--json] | mesh config-rollback <namespace> [--json]\n\
  release keygen --out-key <priv> --out-pub <pub> [--key-id <id>] [--json]\n\
  release sign <binary> --key <priv> --key-id <id> --version <ver> --seq <u64> [opts...] [--out <manifest>]\n\
  release verify <binary> <manifest> --trusted-keys <pub> [--json]\n\
  config sign <ns> <data.json> --key <priv> --key-id <id> --rev <u64> [--parent <sha>] [--publisher <name>] [--ttl <dur>] [--out <bundle>]\n\
  updater <apply|resume|status> [opts...]"
}

fn agent_state_name(s: AgentState) -> &'static str {
    match s {
        AgentState::Unknown => "unknown",
        AgentState::Working => "working",
        AgentState::Idle => "idle",
        AgentState::Blocked => "blocked",
        AgentState::Exited => "exited",
    }
}

fn parse_agent_state(s: &str) -> Option<AgentState> {
    match s {
        "working" => Some(AgentState::Working),
        "idle" => Some(AgentState::Idle),
        "blocked" => Some(AgentState::Blocked),
        "unknown" => Some(AgentState::Unknown),
        "exited" => Some(AgentState::Exited),
        _ => None,
    }
}

fn fleet_state_name(s: FleetPeerState) -> &'static str {
    match s {
        FleetPeerState::Disconnected => "disconnected",
        FleetPeerState::Connecting => "connecting",
        FleetPeerState::Connected => "connected",
        FleetPeerState::Reconnecting => "reconnecting",
    }
}

fn row_plain(row: &Row) -> String {
    let mut s = String::new();
    for cell in &row.cells {
        if cell.wide == 2 {
            continue;
        }
        if cell.grapheme.is_empty() {
            s.push(' ');
        } else {
            for &cp in &cell.grapheme {
                if let Some(ch) = char::from_u32(cp) {
                    s.push(ch);
                }
            }
        }
    }
    while s.ends_with(' ') {
        s.pop();
    }
    s
}

fn read_secret_file(path: &str) -> Result<String, Problem> {
    let raw = fs::read_to_string(path).map_err(|_| Problem::io(format!("cannot open file: {path}")))?;
    if raw.len() > 8192 {
        return Err(Problem::limit(format!("file exceeds 8192 bytes: {path}")));
    }
    let trimmed = raw.trim().to_string();
    if trimmed.is_empty() {
        return Err(Problem::invalid(format!("file is empty: {path}")));
    }
    Ok(trimmed)
}

fn parse_ttl_ms(raw: &str) -> Result<u64, Problem> {
    let mut s = raw.trim().to_string();
    if s.is_empty() {
        return Err(Problem::invalid("empty --ttl value"));
    }
    let mult = if s.ends_with("ms") {
        s.truncate(s.len() - 2);
        1u64
    } else if s.ends_with('s') || s.ends_with('S') {
        s.pop();
        1000u64
    } else if s.ends_with('m') || s.ends_with('M') {
        s.pop();
        60_000u64
    } else if s.ends_with('h') || s.ends_with('H') {
        s.pop();
        3_600_000u64
    } else if s.ends_with('d') || s.ends_with('D') {
        s.pop();
        86_400_000u64
    } else {
        1000u64
    };
    if s.is_empty() || !s.bytes().all(|b| b.is_ascii_digit()) {
        return Err(Problem::invalid(format!("invalid --ttl value: {raw}")));
    }
    let n: u64 = s
        .parse()
        .map_err(|_| Problem::invalid(format!("invalid --ttl value: {raw}")))?;
    n.checked_mul(mult)
        .ok_or_else(|| Problem::invalid(format!("--ttl overflow: {raw}")))
}

fn url_decode(raw: &str) -> String {
    let bytes = raw.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    let hex_val = |b: u8| -> Option<u8> {
        match b {
            b'0'..=b'9' => Some(b - b'0'),
            b'a'..=b'f' => Some(10 + b - b'a'),
            b'A'..=b'F' => Some(10 + b - b'A'),
            _ => None,
        }
    };
    while i < bytes.len() {
        if bytes[i] == b'%' && i + 2 < bytes.len() {
            if let (Some(hi), Some(lo)) = (hex_val(bytes[i + 1]), hex_val(bytes[i + 2])) {
                out.push((hi << 4) | lo);
                i += 3;
                continue;
            }
        }
        if bytes[i] == b'+' {
            out.push(b' ');
        } else {
            out.push(bytes[i]);
        }
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

struct ParsedMeshUri {
    addr: String,
    fp: String,
    invite_id: String,
    secret: String,
}

fn parse_mesh_join_uri(raw: &str) -> Result<ParsedMeshUri, Problem> {
    let s = raw.trim();
    if !s.starts_with("side2://mesh-join") {
        return Err(Problem::invalid(
            "invalid mesh invite URI (expected side2://mesh-join?...)",
        ));
    }
    let Some(q) = s.find('?') else {
        return Err(Problem::invalid("mesh invite URI missing query parameters"));
    };
    let qs = &s[q + 1..];
    let mut out = ParsedMeshUri {
        addr: String::new(),
        fp: String::new(),
        invite_id: String::new(),
        secret: String::new(),
    };
    for pair in qs.split('&') {
        if let Some(eq) = pair.find('=') {
            let k = url_decode(&pair[..eq]);
            let v = url_decode(&pair[eq + 1..]);
            match k.as_str() {
                "addr" => out.addr = v,
                "fp" | "fingerprint" => out.fp = v,
                "invite" | "invite_id" => out.invite_id = v,
                "token" | "secret" => out.secret = v,
                _ => {}
            }
        }
    }
    if out.addr.is_empty()
        || out.fp.is_empty()
        || out.invite_id.is_empty()
        || out.secret.is_empty()
    {
        return Err(Problem::invalid(
            "mesh invite URI missing required fields (addr, fp, invite, token)",
        ));
    }
    Ok(out)
}

fn validate_mcp_profile(profile: &str) -> Result<(), Problem> {
    if profile.is_empty() || profile.len() > 64 || profile.starts_with('.') {
        return Err(Problem::invalid(format!("invalid MCP profile name: {profile}")));
    }
    if !profile
        .bytes()
        .all(|b| b.is_ascii_alphanumeric() || b == b'-' || b == b'_' || b == b'.')
    {
        return Err(Problem::invalid(format!("invalid MCP profile name: {profile}")));
    }
    Ok(())
}

fn cstring_path(p: &Path) -> Result<std::ffi::CString, Problem> {
    std::ffi::CString::new(p.as_os_str().as_bytes())
        .map_err(|_| Problem::invalid("path contains NUL byte"))
}

struct HarnessFile {
    path: PathBuf,
    contents: String,
    before: Option<libc::stat>,
}

impl HarnessFile {
    fn open(path: PathBuf) -> Result<Self, Problem> {
        let cpath = cstring_path(&path)?;
        let fd = unsafe {
            libc::open(
                cpath.as_ptr(),
                libc::O_RDONLY | libc::O_CLOEXEC | libc::O_NOFOLLOW | libc::O_NONBLOCK,
            )
        };
        if fd < 0 {
            let err = io::Error::last_os_error();
            if err.raw_os_error() == Some(libc::ENOENT) {
                return Ok(Self {
                    path,
                    contents: String::new(),
                    before: None,
                });
            }
            return Err(Problem::io(format!("open harness settings: {err}")));
        }
        let owned = unsafe { OwnedFd::from_raw_fd(fd) };
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        if unsafe { libc::fstat(owned.as_raw_fd(), &mut st) } != 0 {
            return Err(Problem::io(format!(
                "stat harness settings: {}",
                io::Error::last_os_error()
            )));
        }
        if (st.st_mode & libc::S_IFMT) != libc::S_IFREG || st.st_uid != unsafe { libc::geteuid() } {
            return Err(Problem::invalid(
                "expected regular harness settings owned by this user",
            ));
        }
        let mut buf = Vec::new();
        let mut chunk = [0u8; 8192];
        loop {
            let n = unsafe {
                libc::read(
                    owned.as_raw_fd(),
                    chunk.as_mut_ptr().cast::<libc::c_void>(),
                    chunk.len(),
                )
            };
            if n < 0 {
                let err = io::Error::last_os_error();
                if err.raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                return Err(Problem::io(format!("read harness settings: {err}")));
            }
            if n == 0 {
                break;
            }
            buf.extend_from_slice(&chunk[..n as usize]);
        }
        let contents = String::from_utf8(buf)
            .map_err(|_| Problem::invalid(format!("invalid UTF-8 in {}", path.display())))?;
        Ok(Self {
            path,
            contents,
            before: Some(st),
        })
    }

    fn json_object(&self) -> Result<Value, Problem> {
        if self.contents.is_empty() {
            return Ok(json!({}));
        }
        // Never echo potentially private file content in error messages.
        match serde_json::from_str::<Value>(&self.contents) {
            Ok(v) if v.is_object() => Ok(v),
            _ => Err(Problem::invalid(format!(
                "expected JSON object in {}",
                self.path.display()
            ))),
        }
    }

    fn replace(&self, data: &[u8]) -> Result<(), Problem> {
        let parent = self
            .path
            .parent()
            .filter(|p| !p.as_os_str().is_empty())
            .unwrap_or_else(|| Path::new("."));
        fs::create_dir_all(parent)
            .map_err(|e| Problem::io(format!("create harness settings dir: {e}")))?;

        let mut rand_buf = [0u8; 6];
        rand::rngs::OsRng.fill_bytes(&mut rand_buf);
        let suffix = hex_encode(&rand_buf);
        let tmp_path = PathBuf::from(format!("{}.side2.{suffix}", self.path.display()));
        let ctmp = cstring_path(&tmp_path)?;
        let cpath = cstring_path(&self.path)?;

        let fd = unsafe {
            libc::open(
                ctmp.as_ptr(),
                libc::O_CREAT | libc::O_EXCL | libc::O_WRONLY | libc::O_CLOEXEC | libc::O_NOFOLLOW,
                0o600 as libc::mode_t,
            )
        };
        if fd < 0 {
            return Err(Problem::io(format!(
                "create private harness settings: {}",
                io::Error::last_os_error()
            )));
        }
        let owned = unsafe { OwnedFd::from_raw_fd(fd) };

        let res = (|| -> Result<(), Problem> {
            if let Some(before) = self.before {
                if unsafe { libc::fchown(owned.as_raw_fd(), u32::MAX, before.st_gid) } != 0 {
                    return Err(Problem::io("preserve settings group failed"));
                }
            }
            let mode = match self.before {
                Some(before) => before.st_mode & 0o600,
                None => 0o600,
            };
            if unsafe { libc::fchmod(owned.as_raw_fd(), mode) } != 0 {
                return Err(Problem::io("set private settings mode failed"));
            }
            let mut off = 0;
            while off < data.len() {
                let n = unsafe {
                    libc::write(
                        owned.as_raw_fd(),
                        data[off..].as_ptr().cast::<libc::c_void>(),
                        data.len() - off,
                    )
                };
                if n < 0 {
                    let err = io::Error::last_os_error();
                    if err.raw_os_error() == Some(libc::EINTR) {
                        continue;
                    }
                    return Err(Problem::io(format!("write harness settings: {err}")));
                }
                if n == 0 {
                    return Err(Problem::io("short write to harness settings"));
                }
                off += n as usize;
            }
            if unsafe { libc::fsync(owned.as_raw_fd()) } != 0 {
                return Err(Problem::io("sync harness settings failed"));
            }
            drop(owned);

            let mut cur: libc::stat = unsafe { std::mem::zeroed() };
            let rc = unsafe { libc::lstat(cpath.as_ptr(), &mut cur) };
            let unchanged = match self.before {
                Some(before) => {
                    rc == 0
                        && cur.st_ino == before.st_ino
                        && cur.st_dev == before.st_dev
                        && cur.st_ctime == before.st_ctime
                        && cur.st_ctime_nsec == before.st_ctime_nsec
                }
                None => rc != 0 && io::Error::last_os_error().raw_os_error() == Some(libc::ENOENT),
            };
            if !unchanged {
                return Err(Problem::invalid("harness settings changed during install"));
            }
            if unsafe { libc::rename(ctmp.as_ptr(), cpath.as_ptr()) } != 0 {
                return Err(Problem::io(format!(
                    "replace harness settings: {}",
                    io::Error::last_os_error()
                )));
            }
            Ok(())
        })();

        if res.is_err() {
            let _ = unsafe { libc::unlink(ctmp.as_ptr()) };
            return res;
        }
        if let Ok(cparent) = cstring_path(parent) {
            let dfd = unsafe {
                libc::open(
                    cparent.as_ptr(),
                    libc::O_RDONLY | libc::O_DIRECTORY | libc::O_CLOEXEC,
                )
            };
            if dfd >= 0 {
                unsafe {
                    libc::fsync(dfd);
                    libc::close(dfd);
                }
            }
        }
        Ok(())
    }
}

fn install_mcp_config(
    harness: &str,
    dry_run: bool,
    config_path: String,
    profile: String,
) -> Result<i32, Problem> {
    if !profile.is_empty() {
        validate_mcp_profile(&profile)?;
    }
    if harness == "nanocoder" {
        return nanocoder::install(dry_run, config_path, Some(&profile));
    }
    let home = std::env::var("HOME").unwrap_or_else(|_| ".".into());
    let local_bin = format!("{home}/.local/bin/side2ctl");
    let bin = if Path::new(&local_bin).exists() {
        local_bin
    } else {
        "side2ctl".to_string()
    };
    let mut mcp_args = vec![Value::String("mcp".into())];
    if !profile.is_empty() {
        mcp_args.push(Value::String("--profile".into()));
        mcp_args.push(Value::String(profile.clone()));
    }
    if harness == "codex" {
        let cfg_path = if config_path.is_empty() {
            format!("{home}/.codex/config.toml")
        } else {
            config_path
        };
        let mut settings = HarnessFile::open(PathBuf::from(&cfg_path))?;
        let header = "[mcp_servers.side2]";
        let args_str = serde_json::to_string(&mcp_args).unwrap_or_else(|_| "[\"mcp\"]".into());
        let bin_str = serde_json::to_string(&bin).unwrap_or_else(|_| "\"side2ctl\"".into());
        let transport = format!("command = {bin_str}\nargs = {args_str}\n");
        let runtime = "env_vars = [\"XDG_RUNTIME_DIR\", \"SIDE2_SOCKET\", \"SIDE2_SESSION_ID\", \"SIDE2_MCP_PROFILE\", \"SIDE2_MCP_TOKEN_FILE\"]\n";

        let raw = &mut settings.contents;
        let mut found = false;
        let mut offset = 0usize;
        for line in raw.split('\n') {
            offset += line.len() + 1;
            let uncommented = match line.find('#') {
                Some(idx) => &line[..idx],
                None => line,
            };
            if uncommented.trim() == header {
                found = true;
                break;
            }
        }
        if !found {
            if !raw.is_empty() && !raw.ends_with('\n') {
                raw.push('\n');
            }
            raw.push('\n');
            raw.push_str(header);
            raw.push('\n');
            raw.push_str(&transport);
            raw.push_str(runtime);
        } else {
            let sec_start = offset.min(raw.len());
            let sec_end = match raw[sec_start..].find("\n[") {
                Some(pos) => sec_start + pos + 1,
                None => raw.len(),
            };
            let mut section = raw[sec_start..sec_end].to_string();
            if section.starts_with(&transport) {
                if !section.contains("env_vars") {
                    raw.insert_str(sec_start + transport.len(), runtime);
                }
            } else if !profile.is_empty() {
                let new_args = format!("args = {args_str}\n");
                if let Some(args_pos) = section.find("args = ") {
                    let line_end = section[args_pos..]
                        .find('\n')
                        .map(|p| args_pos + p + 1)
                        .unwrap_or(section.len());
                    section.replace_range(args_pos..line_end, &new_args);
                } else {
                    section = format!("{transport}{section}");
                }
                if !section.contains("env_vars") {
                    section.push_str(runtime);
                }
                raw.replace_range(sec_start..sec_end, &section);
            }
        }
        if dry_run {
            print!(
                "# dry-run target: {cfg_path}\n# SIDE2 template (existing settings omitted)\n{header}\n{transport}{runtime}"
            );
            return Ok(0);
        }
        settings.replace(settings.contents.as_bytes())?;
        println!("installed SIDE2 MCP server for codex -> {cfg_path}");
        return Ok(0);
    }

    let cfg_path = if config_path.is_empty() {
        match harness {
            "claude" => format!("{home}/.claude.json"),
            "agy" => format!("{home}/.gemini/config/mcp_config.json"),
            _ => {
                return Err(Problem::invalid(format!(
                    "unknown harness (expected claude|codex|agy|nanocoder): {harness}"
                )))
            }
        }
    } else {
        config_path
    };
    let settings = HarnessFile::open(PathBuf::from(&cfg_path))?;
    let mut root = settings.json_object()?;
    if !root.get("mcpServers").map(|v| v.is_object()).unwrap_or(false) {
        root["mcpServers"] = json!({});
    }
    let mut entry = json!({
        "command": bin,
        "args": mcp_args,
    });
    if harness == "claude" {
        entry["type"] = json!("stdio");
    }
    root["mcpServers"]["side2"] = entry;
    if dry_run {
        let preview = json!({"mcpServers": {"side2": root["mcpServers"]["side2"]}});
        println!(
            "# dry-run target: {cfg_path}\n{}",
            serde_json::to_string_pretty(&preview).unwrap_or_default()
        );
        return Ok(0);
    }
    let out = format!(
        "{}\n",
        serde_json::to_string_pretty(&root).unwrap_or_else(|_| "{}".into())
    );
    settings.replace(out.as_bytes())?;
    println!("installed SIDE2 MCP server for {harness} -> {cfg_path}");
    Ok(0)
}

fn install_harness_hooks(
    harness: &str,
    dry_run: bool,
    config_path: String,
) -> Result<i32, Problem> {
    if harness == "nanocoder" {
        return nanocoder::install(dry_run, config_path, None);
    }
    let home = std::env::var("HOME").unwrap_or_else(|_| ".".into());
    let cfg_path = if config_path.is_empty() {
        match harness {
            "claude" => format!("{home}/.claude/settings.json"),
            "codex" => format!("{home}/.codex/hooks.json"),
            "agy" => format!("{home}/.gemini/config/hooks.json"),
            _ => {
                return Err(Problem::invalid(format!(
                    "unknown harness (expected claude|codex|agy|nanocoder): {harness}"
                )))
            }
        }
    } else {
        config_path
    };
    let settings = HarnessFile::open(PathBuf::from(&cfg_path))?;
    let mut root = settings.json_object()?;

    let make_cmd = |state: &str, read_id: bool| -> String {
        let mut base = format!(
            "[ -n \"${{SIDE2_SESSION_ID:-}}\" ] && (side2ctl --socket \"${{SIDE2_SOCKET:-}}\" report-agent \"$SIDE2_SESSION_ID\" --state {state} --source hook --harness {harness}{} >/dev/null 2>&1 || true)",
            if read_id { " --external-id-from-hook" } else { "" }
        );
        if harness == "agy" {
            base.push_str("; printf '{}'");
        }
        base
    };

    let mut preview = json!({});
    if harness == "agy" {
        if !root.get("side2").map(|v| v.is_object()).unwrap_or(false) {
            root["side2"] = json!({});
        }
        root["side2"]["enabled"] = json!(true);
        for (event_name, state) in [
            ("SessionStart", "idle"),
            ("PreInvocation", "working"),
            ("Stop", "idle"),
        ] {
            let cmd_str = make_cmd(state, true);
            let old_cmd = make_cmd(state, false);
            if dry_run {
                preview[event_name] = json!(cmd_str);
            }
            if !root["side2"]
                .get(event_name)
                .map(|v| v.is_array())
                .unwrap_or(false)
            {
                root["side2"][event_name] = json!([]);
            }
            let arr = root["side2"][event_name].as_array_mut().unwrap();
            let mut found = false;
            for entry in arr.iter_mut() {
                if let Some(obj) = entry.as_object_mut() {
                    let cur = obj.get("command").and_then(|v| v.as_str()).unwrap_or("");
                    if cur == cmd_str || cur == old_cmd {
                        obj.insert("command".into(), json!(cmd_str));
                        found = true;
                        break;
                    }
                }
            }
            if !found {
                arr.push(json!({"type": "command", "command": cmd_str, "timeout": 3}));
            }
        }
    } else {
        if !root.get("hooks").map(|v| v.is_object()).unwrap_or(false) {
            root["hooks"] = json!({});
        }
        let nested_hooks = harness == "claude" || harness == "codex";
        let events: &[(&str, &str)] = if harness == "claude" {
            &[
                ("UserPromptSubmit", "working"),
                ("PreToolUse", "working"),
                ("Notification", "claude-notification"),
                ("Stop", "idle"),
            ]
        } else {
            &[
                ("SessionStart", "idle"),
                ("UserPromptSubmit", "working"),
                ("PermissionRequest", "blocked"),
                ("Stop", "idle"),
            ]
        };
        for &(event_name, state) in events {
            let cmd_str = make_cmd(state, true);
            let old_cmd = make_cmd(state, false);
            let blocked_cmd = make_cmd("blocked", true);
            let blocked_old = make_cmd("blocked", false);
            if dry_run {
                preview[event_name] = json!(cmd_str);
            }
            if !root["hooks"]
                .get(event_name)
                .map(|v| v.is_array())
                .unwrap_or(false)
            {
                root["hooks"][event_name] = json!([]);
            }
            let arr = root["hooks"][event_name].as_array_mut().unwrap();
            let mut found = false;
            'outer: for entry in arr.iter_mut() {
                if nested_hooks {
                    if let Some(sub_arr) = entry.get_mut("hooks").and_then(|v| v.as_array_mut()) {
                        for hook in sub_arr.iter_mut() {
                            if let Some(obj) = hook.as_object_mut() {
                                let cur = obj.get("command").and_then(|v| v.as_str()).unwrap_or("");
                                if cur == cmd_str {
                                    found = true;
                                    break 'outer;
                                }
                                if cur == old_cmd
                                    || (harness == "claude"
                                        && event_name == "Notification"
                                        && (cur == blocked_cmd || cur == blocked_old))
                                {
                                    obj.insert("command".into(), json!(cmd_str));
                                    found = true;
                                    break 'outer;
                                }
                            }
                        }
                        continue;
                    }
                }
                if let Some(obj) = entry.as_object_mut() {
                    let cur = obj.get("command").and_then(|v| v.as_str()).unwrap_or("");
                    if cur == cmd_str || cur == old_cmd {
                        obj.insert("command".into(), json!(cmd_str));
                        found = true;
                        break;
                    }
                }
            }
            if !found {
                if harness == "claude" {
                    arr.push(json!({
                        "matcher": "",
                        "hooks": [{"type": "command", "command": cmd_str, "timeout": 3}]
                    }));
                } else {
                    arr.push(json!({
                        "hooks": [{"type": "command", "command": cmd_str, "timeout": 3}]
                    }));
                }
            }
        }
    }

    if dry_run {
        println!(
            "# dry-run target: {cfg_path}\n# SIDE2 commands by event (existing settings omitted)\n{}",
            serde_json::to_string_pretty(&preview).unwrap_or_default()
        );
        return Ok(0);
    }
    let out = format!(
        "{}\n",
        serde_json::to_string_pretty(&root).unwrap_or_else(|_| "{}".into())
    );
    settings.replace(out.as_bytes())?;
    println!("installed fail-open {harness} hooks -> {cfg_path}");
    Ok(0)
}

fn bridge_flags() -> Value {
    let Ok(self_meta) = fs::metadata("/proc/self/exe") else {
        return Value::Null;
    };
    let my_uid = unsafe { libc::geteuid() };
    let Ok(entries) = fs::read_dir("/proc") else {
        return Value::Null;
    };
    let mut bridges = 0u64;
    let mut query = 0u64;
    let mut cleartext = 0u64;
    for item in entries.flatten() {
        let name = item.file_name();
        let Some(ns) = name.to_str() else { continue };
        if ns.is_empty() || !ns.bytes().all(|b| b.is_ascii_digit()) {
            continue;
        }
        let proc_dir = item.path();
        let Ok(st) = fs::metadata(&proc_dir) else { continue };
        if st.uid() != my_uid {
            continue;
        }
        let Ok(exe_meta) = fs::metadata(proc_dir.join("exe")) else { continue };
        if exe_meta.dev() != self_meta.dev() || exe_meta.ino() != self_meta.ino() {
            continue;
        }
        let Ok(cmdline) = fs::read(proc_dir.join("cmdline")) else { continue };
        let mut parts = cmdline.split(|&b| b == 0).skip(1);
        let mut bridge = false;
        let mut q = false;
        let mut plain = false;
        while let Some(arg) = parts.next() {
            if arg.is_empty() {
                continue;
            }
            let s = String::from_utf8_lossy(arg);
            if s == "ctl" && !bridge {
                continue;
            }
            if matches!(
                s.as_ref(),
                "--socket"
                    | "--ws-socket"
                    | "--listen"
                    | "--token"
                    | "--token-file"
                    | "--peer"
                    | "--tls-cert"
                    | "--tls-key"
                    | "--state-dir"
            ) {
                let _ = parts.next();
                continue;
            }
            if !bridge && s != "ws-serve" {
                break;
            }
            bridge = true;
            if s == "--allow-query-token" {
                q = true;
            }
            if s == "--allow-cleartext-ws" {
                plain = true;
            }
        }
        if bridge {
            bridges += 1;
            if q {
                query += 1;
            }
            if plain {
                cleartext += 1;
            }
        }
    }
    json!({
        "matching_processes": bridges,
        "allow_query_token": query,
        "allow_cleartext_ws": cleartext,
    })
}

fn run_doctor(ws: &Path) -> Result<Value, Problem> {
    let mut welcome = Value::Null;
    let recovery = ws_v2_call(
        ws,
        "workspace.recover_sessions",
        json!({"dry_run": true}),
        5,
        Some(&mut welcome),
    )?;
    let mut out = json!({
        "listeners": welcome.get("listeners").cloned().unwrap_or(Value::Null),
        "unavailable": welcome.get("unavailable").cloned().unwrap_or_else(|| json!([])),
        "recovery": {
            "mode": recovery.get("mode").cloned().unwrap_or(Value::Null),
            "pending": recovery.get("pending").and_then(|v| v.as_array()).map(|a| a.len()).unwrap_or(0),
            "failed": recovery.get("failed").and_then(|v| v.as_array()).map(|a| a.len()).unwrap_or(0),
            "recovered": recovery.get("recovered").and_then(|v| v.as_array()).map(|a| a.len()).unwrap_or(0),
        },
        "v1_local_same_binary": bridge_flags(),
        "credentials": Value::Null,
        "mesh_pins": Value::Null,
    });
    if let Ok(tokens) = ws_v2_call(ws, "token.list", json!({}), 5, None) {
        if let Some(arr) = tokens.get("tokens").and_then(|v| v.as_array()) {
            let mut active = 0u64;
            let mut indefinite = 0u64;
            let mut legacy = 0u64;
            let mut next = 0u64;
            for t in arr {
                if !t.get("active").and_then(|v| v.as_bool()).unwrap_or(false) {
                    continue;
                }
                active += 1;
                if t.get("v1_only").and_then(|v| v.as_bool()).unwrap_or(false) {
                    legacy += 1;
                }
                let end = t.get("expires_at_ms").and_then(|v| v.as_u64()).unwrap_or(0);
                if end == 0 {
                    indefinite += 1;
                } else if next == 0 || end < next {
                    next = end;
                }
            }
            out["credentials"] = json!({
                "active": active,
                "no_expiry": indefinite,
                "next_expiry_ms": next,
                "v1_only": legacy,
            });
        }
    }
    if let Ok(pins) = ws_v2_call(ws, "mesh.list", json!({}), 5, None) {
        if let Some(arr) = pins.get("peers").and_then(|v| v.as_array()) {
            let active = arr
                .iter()
                .filter(|p| p.get("active").and_then(|v| v.as_bool()).unwrap_or(false))
                .count();
            out["mesh_pins"] = json!({
                "active": active,
                "total": arr.len(),
            });
        }
    }
    Ok(out)
}

fn write_text_file_atomic(path: &str, content: &str) -> Result<(), Problem> {
    let p = Path::new(path);
    if let Some(parent) = p.parent().filter(|d| !d.as_os_str().is_empty()) {
        fs::create_dir_all(parent).map_err(|e| Problem::io(format!("mkdir {}: {e}", parent.display())))?;
    }
    let tmp = format!("{path}.tmp.{}", std::process::id());
    fs::write(&tmp, content.as_bytes())
        .map_err(|e| Problem::io(format!("failed writing file {path}: {e}")))?;
    fs::rename(&tmp, path).map_err(|e| Problem::io(format!("failed renaming {path}: {e}")))?;
    Ok(())
}

fn read_text_file_capped(path: &str, max_bytes: usize) -> Result<String, Problem> {
    let raw = fs::read_to_string(path).map_err(|_| Problem::io(format!("cannot open file: {path}")))?;
    if raw.len() > max_bytes {
        return Err(Problem::limit(format!("file exceeds size limit: {path}")));
    }
    Ok(raw)
}

pub fn run_ctl_main(args: &[String]) -> i32 {
    match run_ctl_inner(args) {
        Ok(code) => code,
        Err(e) => {
            eprintln!("side2ctl: {}", e.message);
            1
        }
    }
}

fn run_ctl_inner(args: &[String]) -> Result<i32, Problem> {
    let mut i = 1usize;
    let mut sock_path = default_socket();
    let mut ws_sock_override = String::new();
    while i + 1 < args.len() {
        match args[i].as_str() {
            "--socket" => {
                sock_path = PathBuf::from(&args[i + 1]);
                i += 2;
            }
            "--ws-socket" => {
                ws_sock_override = args[i + 1].clone();
                i += 2;
            }
            _ => break,
        }
    }
    let cmd = if i < args.len() {
        let c = args[i].clone();
        i += 1;
        c
    } else {
        "status".to_string()
    };

    if cmd == "--help" || cmd == "-h" {
        eprintln!("{}", usage_text());
        return Ok(0);
    }

    let explicit_ws = if ws_sock_override.is_empty() {
        None
    } else {
        Some(Path::new(&ws_sock_override))
    };

    match cmd.as_str() {
        "hook-install" => {
            if i >= args.len() {
                return Err(Problem::invalid("hook-install requires <claude|codex|agy|nanocoder>"));
            }
            let harness = args[i].clone();
            i += 1;
            let mut dry_run = false;
            let mut cfg = String::new();
            while i < args.len() {
                let a = &args[i];
                i += 1;
                if a == "--dry-run" {
                    dry_run = true;
                } else if a == "--config-path" && i < args.len() {
                    cfg = args[i].clone();
                    i += 1;
                } else {
                    return Err(Problem::invalid(format!("unknown option: {a}")));
                }
            }
            return install_harness_hooks(&harness, dry_run, cfg);
        }
        "mcp-install" => {
            if i >= args.len() {
                return Err(Problem::invalid("mcp-install requires <claude|codex|agy|nanocoder>"));
            }
            let harness = args[i].clone();
            i += 1;
            let mut dry_run = false;
            let mut cfg = String::new();
            let mut profile = String::new();
            while i < args.len() {
                let a = &args[i];
                i += 1;
                if a == "--dry-run" {
                    dry_run = true;
                } else if a == "--config-path" && i < args.len() {
                    cfg = args[i].clone();
                    i += 1;
                } else if a == "--profile" && i < args.len() {
                    profile = args[i].clone();
                    i += 1;
                } else {
                    return Err(Problem::invalid(format!("unknown option: {a}")));
                }
            }
            return install_mcp_config(&harness, dry_run, cfg, profile);
        }
        "mcp" => {
            let mut profile = std::env::var("SIDE2_MCP_PROFILE")
                .ok()
                .filter(|s| !s.is_empty())
                .unwrap_or_else(|| "default".into());
            let mut token_file = std::env::var("SIDE2_MCP_TOKEN_FILE")
                .ok()
                .filter(|s| !s.is_empty())
                .unwrap_or_default();
            while i < args.len() {
                let a = &args[i];
                i += 1;
                if a == "--profile" && i < args.len() {
                    profile = args[i].clone();
                    i += 1;
                } else if a == "--token-file" && i < args.len() {
                    token_file = args[i].clone();
                    i += 1;
                } else if a == "--socket" && i < args.len() {
                    sock_path = PathBuf::from(&args[i]);
                    i += 1;
                } else {
                    return Err(Problem::invalid(format!("unknown mcp option: {a}")));
                }
            }
            validate_mcp_profile(&profile)?;
            let mut client_name = "side2-mcp".to_string();
            if let Ok(env_sid) = std::env::var("SIDE2_SESSION_ID") {
                if let Ok(sid) = env_sid.parse::<u64>() {
                    if sid > 0 {
                        client_name.push_str(&format!(":sid={sid}"));
                    }
                }
            }
            // Cold-start resilient initial connect attempt.
            let initial_fd = (|| -> Result<OwnedFd, Problem> {
                let mut cli = IpcClient::connect(&sock_path, 2000)?;
                match cli.call(
                    Message::Hello(Hello {
                        version: PROTOCOL_VERSION,
                        client_name: client_name.clone(),
                    }),
                    2000,
                )? {
                    Message::Welcome(_) => {}
                    _ => return Err(Problem::invalid("unexpected reply to Hello")),
                }
                if !token_file.is_empty() {
                    let secret = read_secret_file(&token_file)?;
                    match cli.call(Message::AuthenticateToken(AuthenticateToken { token: secret }), 2000)? {
                        Message::Ack(_) => {}
                        _ => return Err(Problem::invalid("unexpected reply to AuthenticateToken")),
                    }
                }
                side2_net::unix_io::set_socket_timeouts(cli.raw_fd(), 0);
                Ok(cli.fd)
            })()
            .ok();
            let token_path = if token_file.is_empty() {
                None
            } else {
                Some(PathBuf::from(token_file))
            };
            return Ok(run_mcp_bridge(
                initial_fd,
                sock_path,
                PROTOCOL_VERSION,
                client_name,
                profile,
                token_path,
            ));
        }
        "ws-serve" => {
            return Err(Problem::invalid(
                "ws-serve (Phone Protocol v1) has been retired; use native side2.v2 WebSocket",
            ));
        }
        "updater" => {
            let mut fwd = vec![args.first().cloned().unwrap_or_else(|| "side2d".into())];
            fwd.extend_from_slice(&args[i..]);
            return Ok(run_updater_main(&fwd));
        }
        "release" => {
            if i >= args.len() {
                return Err(Problem::invalid(usage_text()));
            }
            let sub = args[i].as_str();
            i += 1;
            match sub {
                "keygen" => {
                    let mut out_key = String::new();
                    let mut out_pub = String::new();
                    let mut key_id = String::new();
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--out-key" && i < args.len() {
                            out_key = args[i].clone();
                            i += 1;
                        } else if a == "--out-pub" && i < args.len() {
                            out_pub = args[i].clone();
                            i += 1;
                        } else if a == "--key-id" && i < args.len() {
                            key_id = args[i].clone();
                            i += 1;
                        } else if a == "--json" {
                            json_out = true;
                        } else {
                            return Err(Problem::invalid(format!("unknown release keygen option: {a}")));
                        }
                    }
                    if out_key.is_empty() || out_pub.is_empty() {
                        return Err(Problem::invalid(
                            "release keygen requires --out-key <priv> and --out-pub <pub>",
                        ));
                    }
                    if key_id.is_empty() {
                        key_id = format!("op-{}", hex_encode(&random_bytes(4)));
                    }
                    let kp = generate_release_keypair(Path::new(&out_key), Path::new(&out_pub), &key_id)?;
                    if json_out {
                        println!(
                            "{}",
                            serde_json::to_string_pretty(&json!({
                                "key_id": kp.key_id,
                                "fingerprint": kp.fingerprint_hex,
                                "private_key_path": kp.private_key_path,
                                "public_key_path": kp.public_key_path,
                            }))
                            .unwrap_or_default()
                        );
                    } else {
                        println!("key_id={}", kp.key_id);
                        println!("fingerprint={}", kp.fingerprint_hex);
                        println!("private_key_path={}", kp.private_key_path.display());
                        println!("public_key_path={}", kp.public_key_path.display());
                    }
                    return Ok(0);
                }
                "sign" => {
                    let mut binary_path = String::new();
                    let mut key_path = String::new();
                    let mut key_id = String::new();
                    let mut out_path = String::new();
                    let mut params = ReleaseSignParams {
                        channel: "stable".into(),
                        version: String::new(),
                        git_sha: {
                            let g = current_release_git_sha();
                            if g.is_empty() { "unknown".into() } else { g.into() }
                        },
                        target_os: current_target_os().into(),
                        target_arch: current_target_arch().into(),
                        abi_floor: current_abi_floor().into(),
                        release_seq: 0,
                        min_state_schema: current_state_schema_version(),
                        max_state_schema: current_state_schema_version(),
                        min_holder_rev: current_holder_protocol_rev(),
                        issued_at_ms: 0,
                        expires_at_ms: 0,
                    };
                    let mut ttl_ms = 30u64 * 86_400 * 1000;
                    let mut has_seq = false;
                    let mut has_issued = false;
                    let mut has_expires = false;
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--key" && i < args.len() {
                            key_path = args[i].clone();
                            i += 1;
                        } else if a == "--key-id" && i < args.len() {
                            key_id = args[i].clone();
                            i += 1;
                        } else if a == "--version" && i < args.len() {
                            params.version = args[i].clone();
                            i += 1;
                        } else if a == "--seq" && i < args.len() {
                            params.release_seq = args[i]
                                .parse()
                                .map_err(|_| Problem::invalid("invalid --seq"))?;
                            has_seq = true;
                            i += 1;
                        } else if a == "--channel" && i < args.len() {
                            params.channel = args[i].clone();
                            i += 1;
                        } else if a == "--git-sha" && i < args.len() {
                            params.git_sha = args[i].clone();
                            i += 1;
                        } else if a == "--arch" && i < args.len() {
                            params.target_arch = args[i].clone();
                            i += 1;
                        } else if a == "--os" && i < args.len() {
                            params.target_os = args[i].clone();
                            i += 1;
                        } else if a == "--abi" && i < args.len() {
                            params.abi_floor = args[i].clone();
                            i += 1;
                        } else if a == "--min-state-schema" && i < args.len() {
                            params.min_state_schema = args[i]
                                .parse()
                                .map_err(|_| Problem::invalid("invalid --min-state-schema"))?;
                            i += 1;
                        } else if a == "--max-state-schema" && i < args.len() {
                            params.max_state_schema = args[i]
                                .parse()
                                .map_err(|_| Problem::invalid("invalid --max-state-schema"))?;
                            i += 1;
                        } else if a == "--min-holder-rev" && i < args.len() {
                            params.min_holder_rev = args[i]
                                .parse()
                                .map_err(|_| Problem::invalid("invalid --min-holder-rev"))?;
                            i += 1;
                        } else if a == "--ttl" && i < args.len() {
                            ttl_ms = parse_ttl_ms(&args[i])?;
                            i += 1;
                        } else if a == "--issued-at-ms" && i < args.len() {
                            params.issued_at_ms = args[i]
                                .parse()
                                .map_err(|_| Problem::invalid("invalid --issued-at-ms"))?;
                            has_issued = true;
                            i += 1;
                        } else if a == "--expires-at-ms" && i < args.len() {
                            params.expires_at_ms = args[i]
                                .parse()
                                .map_err(|_| Problem::invalid("invalid --expires-at-ms"))?;
                            has_expires = true;
                            i += 1;
                        } else if a == "--out" && i < args.len() {
                            out_path = args[i].clone();
                            i += 1;
                        } else if a == "--json" {
                            json_out = true;
                        } else if !a.starts_with('-') && binary_path.is_empty() {
                            binary_path = a.clone();
                        } else {
                            return Err(Problem::invalid(format!("unknown release sign option: {a}")));
                        }
                    }
                    if binary_path.is_empty()
                        || key_path.is_empty()
                        || key_id.is_empty()
                        || params.version.is_empty()
                        || !has_seq
                    {
                        return Err(Problem::invalid(
                            "release sign requires <binary_path> --key <priv> --key-id <id> --version <ver> --seq <u64>",
                        ));
                    }
                    if !has_issued {
                        params.issued_at_ms = wall_now_ms();
                    }
                    if !has_expires {
                        params.expires_at_ms = params.issued_at_ms.saturating_add(ttl_ms);
                    }
                    let priv_pem = read_text_file_capped(&key_path, 64 * 1024)?;
                    let signed =
                        sign_release_binary(Path::new(&binary_path), &priv_pem, &key_id, &params)?;
                    let out_json = format!("{}\n", signed.canonical_json);
                    if !out_path.is_empty() {
                        write_text_file_atomic(&out_path, &out_json)?;
                        if json_out {
                            println!(
                                "{}",
                                serde_json::to_string_pretty(&json!({
                                    "ok": true,
                                    "manifest_path": out_path,
                                    "sha256": signed.manifest.sha256,
                                    "size": signed.manifest.size,
                                    "release_seq": signed.manifest.release_seq,
                                    "version": signed.manifest.version,
                                    "channel": signed.manifest.channel,
                                }))
                                .unwrap_or_default()
                            );
                        } else {
                            println!(
                                "signed manifest={out_path} seq={} sha256={}",
                                signed.manifest.release_seq, signed.manifest.sha256
                            );
                        }
                    } else {
                        print!("{out_json}");
                    }
                    return Ok(0);
                }
                "verify" => {
                    let mut binary_path = String::new();
                    let mut manifest_path = String::new();
                    let mut trusted_keys_path = String::new();
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--trusted-keys" && i < args.len() {
                            trusted_keys_path = args[i].clone();
                            i += 1;
                        } else if a == "--json" {
                            json_out = true;
                        } else if !a.starts_with('-') && binary_path.is_empty() {
                            binary_path = a.clone();
                        } else if !a.starts_with('-') && manifest_path.is_empty() {
                            manifest_path = a.clone();
                        } else {
                            return Err(Problem::invalid(format!("unknown release verify option: {a}")));
                        }
                    }
                    if binary_path.is_empty()
                        || manifest_path.is_empty()
                        || trusted_keys_path.is_empty()
                    {
                        return Err(Problem::invalid(
                            "release verify requires <binary_path> <manifest_path> --trusted-keys <pub_path>",
                        ));
                    }
                    let trusted = TrustedReleaseKeys::load_file(Path::new(&trusted_keys_path))?;
                    let manifest_raw = read_text_file_capped(&manifest_path, 64 * 1024)?;
                    let vr = verify_manifest_stateless(
                        &manifest_raw,
                        &trusted,
                        &HostReleaseCaps::local_default(),
                        wall_now_ms(),
                    );
                    if !vr.ok || vr.manifest.is_none() {
                        if json_out {
                            println!(
                                "{}",
                                serde_json::to_string_pretty(&json!({"ok": false, "error": vr.error}))
                                    .unwrap_or_default()
                            );
                        } else {
                            eprintln!("side2ctl release verify FAILED: {}", vr.error);
                        }
                        return Ok(1);
                    }
                    let m = vr.manifest.unwrap();
                    let dig = hash_file_streaming(Path::new(&binary_path), MAX_RELEASE_BINARY_BYTES)?;
                    if dig.size != m.size || dig.sha256_hex != m.sha256 {
                        let err = format!(
                            "binary digest mismatch (expected sha256={} size={}, got sha256={} size={})",
                            m.sha256, m.size, dig.sha256_hex, dig.size
                        );
                        if json_out {
                            println!(
                                "{}",
                                serde_json::to_string_pretty(&json!({"ok": false, "error": err}))
                                    .unwrap_or_default()
                            );
                        } else {
                            eprintln!("side2ctl release verify FAILED: {err}");
                        }
                        return Ok(1);
                    }
                    if json_out {
                        println!(
                            "{}",
                            serde_json::to_string_pretty(&json!({
                                "ok": true,
                                "version": m.version,
                                "channel": m.channel,
                                "release_seq": m.release_seq,
                                "sha256": m.sha256,
                                "size": m.size,
                                "key_id": m.key_id,
                            }))
                            .unwrap_or_default()
                        );
                    } else {
                        println!(
                            "verified ok version={} seq={} sha256={} key_id={}",
                            m.version, m.release_seq, m.sha256, m.key_id
                        );
                    }
                    return Ok(0);
                }
                _ => return Err(Problem::invalid(usage_text())),
            }
        }
        "config" => {
            if i >= args.len() {
                return Err(Problem::invalid(usage_text()));
            }
            let sub = args[i].as_str();
            i += 1;
            if sub != "sign" {
                return Err(Problem::invalid(usage_text()));
            }
            let mut ns = String::new();
            let mut data_path = String::new();
            let mut key_path = String::new();
            let mut key_id = String::new();
            let mut parent_sha = String::new();
            let mut publisher = String::new();
            let mut out_path = String::new();
            let mut rev = 0u64;
            let mut has_rev = false;
            let mut ttl_ms = 30u64 * 86_400 * 1000;
            let mut issued_at = 0u64;
            let mut expires_at = 0u64;
            let mut has_issued = false;
            let mut has_expires = false;
            let mut json_out = false;
            while i < args.len() {
                let a = &args[i];
                i += 1;
                if a == "--key" && i < args.len() {
                    key_path = args[i].clone();
                    i += 1;
                } else if a == "--key-id" && i < args.len() {
                    key_id = args[i].clone();
                    i += 1;
                } else if a == "--rev" && i < args.len() {
                    rev = args[i].parse().map_err(|_| Problem::invalid("invalid --rev"))?;
                    has_rev = true;
                    i += 1;
                } else if a == "--parent" && i < args.len() {
                    parent_sha = args[i].clone();
                    i += 1;
                } else if a == "--publisher" && i < args.len() {
                    publisher = args[i].clone();
                    i += 1;
                } else if a == "--ttl" && i < args.len() {
                    ttl_ms = parse_ttl_ms(&args[i])?;
                    i += 1;
                } else if a == "--issued-at-ms" && i < args.len() {
                    issued_at = args[i]
                        .parse()
                        .map_err(|_| Problem::invalid("invalid --issued-at-ms"))?;
                    has_issued = true;
                    i += 1;
                } else if a == "--expires-at-ms" && i < args.len() {
                    expires_at = args[i]
                        .parse()
                        .map_err(|_| Problem::invalid("invalid --expires-at-ms"))?;
                    has_expires = true;
                    i += 1;
                } else if a == "--out" && i < args.len() {
                    out_path = args[i].clone();
                    i += 1;
                } else if a == "--json" {
                    json_out = true;
                } else if !a.starts_with('-') && ns.is_empty() {
                    ns = a.clone();
                } else if !a.starts_with('-') && data_path.is_empty() {
                    data_path = a.clone();
                } else {
                    return Err(Problem::invalid(format!("unknown config sign option: {a}")));
                }
            }
            if ns.is_empty() || data_path.is_empty() || key_path.is_empty() || key_id.is_empty() || !has_rev {
                return Err(Problem::invalid(
                    "config sign requires <namespace> <data.json> --key <priv> --key-id <id> --rev <u64>",
                ));
            }
            if publisher.is_empty() {
                let mut hbuf = [0u8; 256];
                if unsafe { libc::gethostname(hbuf.as_mut_ptr().cast(), hbuf.len() - 1) } == 0 {
                    let end = hbuf.iter().position(|&b| b == 0).unwrap_or(hbuf.len());
                    let s = String::from_utf8_lossy(&hbuf[..end]).to_string();
                    publisher = if s.is_empty() { "operator".into() } else { s };
                } else {
                    publisher = "operator".into();
                }
            }
            let wall = wall_now_ms();
            if !has_issued {
                issued_at = wall;
            }
            if !has_expires {
                expires_at = issued_at.saturating_add(ttl_ms);
            }
            let data_raw = read_text_file_capped(&data_path, 2 * 1024 * 1024)?;
            let parsed_res = parse_json_strict(&data_raw, 2 * 1024 * 1024, 32);
            if !parsed_res.ok {
                return Err(Problem::invalid(format!(
                    "invalid config data JSON: {}",
                    parsed_res.error
                )));
            }
            let priv_pem = read_text_file_capped(&key_path, 64 * 1024)?;

            let mut bundle = MeshConfigBundle {
                ns,
                revision: rev,
                parent_sha256: parent_sha,
                issued_at_ms: issued_at,
                expires_at_ms: expires_at,
                publisher,
                data: parsed_res.value,
                ..MeshConfigBundle::default()
            };
            sign_config_bundle(&mut bundle, &priv_pem, &key_id)?;
            let out_json = format!(
                "{}\n",
                serde_json::to_string_pretty(&bundle_to_json(&bundle)).unwrap_or_default()
            );
            if !out_path.is_empty() {
                write_text_file_atomic(&out_path, &out_json)?;
                if json_out {
                    println!(
                        "{}",
                        serde_json::to_string_pretty(&json!({
                            "ok": true,
                            "bundle_path": out_path,
                            "namespace": bundle.ns,
                            "revision": bundle.revision,
                            "sha256": bundle.sha256,
                            "key_id": bundle.key_id,
                        }))
                        .unwrap_or_default()
                    );
                } else {
                    println!(
                        "signed config={out_path} ns={} rev={} sha256={}",
                        bundle.ns, bundle.revision, bundle.sha256
                    );
                }
            } else {
                print!("{out_json}");
            }
            return Ok(0);
        }
        "doctor" => {
            let mut ws = derive_ws_unix_path(&sock_path, explicit_ws);
            let mut compact = false;
            while i < args.len() {
                let a = &args[i];
                i += 1;
                if a == "--json" {
                    compact = true;
                } else if a == "--ws-socket" && i < args.len() {
                    ws = PathBuf::from(&args[i]);
                    i += 1;
                } else {
                    return Err(Problem::invalid("unknown doctor option"));
                }
            }
            let doc = run_doctor(&ws)?;
            if compact {
                println!("{}", serde_json::to_string(&doc).unwrap_or_default());
            } else {
                println!("{}", serde_json::to_string_pretty(&doc).unwrap_or_default());
            }
            return Ok(0);
        }
        "stats" => {
            let mut ws = derive_ws_unix_path(&sock_path, explicit_ws);
            let mut compact = false;
            while i < args.len() {
                let a = &args[i];
                i += 1;
                if a == "--json" {
                    compact = true;
                } else if a == "--ws-socket" && i < args.len() {
                    ws = PathBuf::from(&args[i]);
                    i += 1;
                } else {
                    return Err(Problem::invalid("unknown stats option"));
                }
            }
            let doc = ws_v2_call(&ws, "daemon.stats", json!({}), 5, None)?;
            if compact {
                println!("{}", serde_json::to_string(&doc).unwrap_or_default());
            } else {
                println!("{}", serde_json::to_string_pretty(&doc).unwrap_or_default());
            }
            return Ok(0);
        }
        "recover-sessions" => {
            let mut ws = derive_ws_unix_path(&sock_path, explicit_ws);
            let mut dry_run = false;
            let mut json_out = false;
            let mut session_id: Option<u64> = None;
            while i < args.len() {
                let a = &args[i];
                i += 1;
                if a == "--status" || a == "--dry-run" {
                    dry_run = true;
                } else if a == "--json" {
                    json_out = true;
                } else if a == "--session" && i < args.len() {
                    session_id = Some(args[i].parse().map_err(|_| Problem::invalid("invalid --session"))?);
                    i += 1;
                } else if let Some(rest) = a.strip_prefix("--session=") {
                    session_id = Some(rest.parse().map_err(|_| Problem::invalid("invalid --session"))?);
                } else if a == "--ws-socket" && i < args.len() {
                    ws = PathBuf::from(&args[i]);
                    i += 1;
                } else {
                    return Err(Problem::invalid(format!("unknown recover-sessions option: {a}")));
                }
            }
            let mut params = json!({"dry_run": dry_run});
            if let Some(sid) = session_id {
                params["session_id"] = json!(sid);
            }
            let res = ws_v2_call(&ws, "workspace.recover_sessions", params, 30, None)?;
            if json_out {
                println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
            } else {
                let pending = res.get("pending").and_then(|v| v.as_array());
                let recovered = res.get("recovered").and_then(|v| v.as_array());
                let failed = res.get("failed").and_then(|v| v.as_array());
                println!(
                    "mode={} pending={} recovered={} failed={}",
                    res.get("mode").and_then(|v| v.as_str()).unwrap_or("unknown"),
                    pending.map(|a| a.len()).unwrap_or(0),
                    recovered.map(|a| a.len()).unwrap_or(0),
                    failed.map(|a| a.len()).unwrap_or(0),
                );
                for (tag, arr) in [("pending", pending), ("recovered", recovered), ("failed", failed)] {
                    if let Some(items) = arr {
                        for item in items {
                            let err = item.get("error").and_then(|v| v.as_str()).unwrap_or("");
                            print!(
                                "{tag}\tsession={}\tharness={}\texternal_id={}\tpane={}\tcwd={}",
                                item.get("session_id").and_then(|v| v.as_str()).unwrap_or(""),
                                item.get("harness").and_then(|v| v.as_str()).unwrap_or(""),
                                item.get("external_session_id").and_then(|v| v.as_str()).unwrap_or(""),
                                item.get("pane_name").and_then(|v| v.as_str()).unwrap_or(""),
                                item.get("cwd").and_then(|v| v.as_str()).unwrap_or(""),
                            );
                            if !err.is_empty() {
                                print!("\terror={err}");
                            }
                            println!();
                        }
                    }
                }
            }
            return Ok(0);
        }
        "token" => {
            if i >= args.len() {
                return Err(Problem::invalid(usage_text()));
            }
            let sub = args[i].as_str();
            i += 1;
            let mut ws = derive_ws_unix_path(&sock_path, explicit_ws);
            match sub {
                "issue" => {
                    if i >= args.len() {
                        return Err(Problem::invalid("token issue requires <label> --scopes <csv>"));
                    }
                    let mut label = String::new();
                    let mut scopes = String::new();
                    let mut spaces: Vec<String> = Vec::new();
                    let mut session_ids: Vec<u64> = Vec::new();
                    let mut hosts: Vec<String> = Vec::new();
                    let mut ttl_ms = 0u64;
                    let mut v1_only = false;
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--scopes" && i < args.len() {
                            scopes = args[i].clone();
                            i += 1;
                        } else if a == "--space" && i < args.len() {
                            spaces.push(args[i].clone());
                            i += 1;
                        } else if a == "--session" && i < args.len() {
                            session_ids.push(args[i].parse().map_err(|_| Problem::invalid("invalid --session"))?);
                            i += 1;
                        } else if a == "--host" && i < args.len() {
                            hosts.push(args[i].clone());
                            i += 1;
                        } else if a == "--ttl" && i < args.len() {
                            ttl_ms = parse_ttl_ms(&args[i])?;
                            i += 1;
                        } else if a == "--v1-only" {
                            v1_only = true;
                        } else if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else if !a.starts_with('-') && label.is_empty() {
                            label = a.clone();
                        } else {
                            return Err(Problem::invalid(format!("unknown token issue option: {a}")));
                        }
                    }
                    if label.is_empty() || scopes.is_empty() {
                        return Err(Problem::invalid("token issue requires <label> and --scopes <csv>"));
                    }
                    let mut params = json!({
                        "label": label,
                        "scopes": scopes,
                        "v1_only": v1_only,
                        "ttl_ms": ttl_ms,
                    });
                    if !spaces.is_empty() {
                        params["spaces"] = json!(spaces);
                    }
                    if !session_ids.is_empty() {
                        params["session_ids"] = json!(session_ids);
                    }
                    if !hosts.is_empty() {
                        params["hosts"] = json!(hosts);
                    }
                    let res = ws_v2_call(&ws, "token.issue", params, 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        println!("token_id={}", res.get("token_id").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("label={}", res.get("label").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("scopes={}", res.get("scopes").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("token={}", res.get("token").and_then(|v| v.as_str()).unwrap_or(""));
                    }
                    return Ok(0);
                }
                "list" | "ls" => {
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else {
                            return Err(Problem::invalid(format!("unknown token list option: {a}")));
                        }
                    }
                    let res = ws_v2_call(&ws, "token.list", json!({}), 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        let toks = res.get("tokens").and_then(|v| v.as_array());
                        match toks {
                            Some(arr) if !arr.is_empty() => {
                                for t in arr {
                                    println!(
                                        "{}\t{}\t{}\t{}",
                                        t.get("token_id").and_then(|v| v.as_str()).unwrap_or(""),
                                        t.get("label").and_then(|v| v.as_str()).unwrap_or(""),
                                        if t.get("active").and_then(|v| v.as_bool()).unwrap_or(false) {
                                            "active"
                                        } else {
                                            "revoked"
                                        },
                                        t.get("scopes").and_then(|v| v.as_str()).unwrap_or(""),
                                    );
                                }
                            }
                            _ => println!("no tokens"),
                        }
                    }
                    return Ok(0);
                }
                "revoke" => {
                    let mut token_id = String::new();
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else if !a.starts_with('-') && token_id.is_empty() {
                            token_id = a.clone();
                        } else {
                            return Err(Problem::invalid(format!("unknown token revoke option: {a}")));
                        }
                    }
                    if token_id.is_empty() {
                        return Err(Problem::invalid("token revoke requires <token_id>"));
                    }
                    let res = ws_v2_call(&ws, "token.revoke", json!({"token_id": token_id}), 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        println!(
                            "revoked={} token_id={token_id}",
                            res.get("revoked").and_then(|v| v.as_bool()).unwrap_or(false)
                        );
                    }
                    return Ok(0);
                }
                _ => return Err(Problem::invalid(usage_text())),
            }
        }
        "mesh" => {
            if i >= args.len() {
                return Err(Problem::invalid(usage_text()));
            }
            let sub = args[i].as_str();
            i += 1;
            let mut ws = derive_ws_unix_path(&sock_path, explicit_ws);
            match sub {
                "identity" => {
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else {
                            return Err(Problem::invalid(format!("unknown mesh identity option: {a}")));
                        }
                    }
                    let res = ws_v2_call(&ws, "mesh.identity", json!({}), 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        println!("peer_id={}", res.get("peer_id").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("short_id={}", res.get("short_id").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("fingerprint={}", res.get("fingerprint").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("mesh_listen={}", res.get("mesh_listen").and_then(|v| v.as_str()).unwrap_or(""));
                    }
                    return Ok(0);
                }
                "invite" => {
                    let mut label = String::new();
                    let mut scopes = String::new();
                    let mut addr = String::new();
                    let mut ttl_ms = 0u64;
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--label" && i < args.len() {
                            label = args[i].clone();
                            i += 1;
                        } else if a == "--scopes" && i < args.len() {
                            scopes = args[i].clone();
                            i += 1;
                        } else if a == "--ttl" && i < args.len() {
                            ttl_ms = parse_ttl_ms(&args[i])?;
                            i += 1;
                        } else if a == "--addr" && i < args.len() {
                            addr = args[i].clone();
                            i += 1;
                        } else if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else if !a.starts_with('-') && label.is_empty() {
                            label = a.clone();
                        } else {
                            return Err(Problem::invalid(format!("unknown mesh invite option: {a}")));
                        }
                    }
                    if label.is_empty() {
                        return Err(Problem::invalid("mesh invite requires --label <name>"));
                    }
                    let mut params = json!({"label": label});
                    if !scopes.is_empty() {
                        params["scopes"] = json!(scopes);
                    }
                    if ttl_ms > 0 {
                        params["ttl_ms"] = json!(ttl_ms);
                    }
                    if !addr.is_empty() {
                        params["addr"] = json!(addr);
                    }
                    let res = ws_v2_call(&ws, "mesh.invite", params, 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        println!("invite_id={}", res.get("invite_id").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("short_code={}", res.get("short_code").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("fingerprint={}", res.get("fingerprint").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("uri={}", res.get("uri").and_then(|v| v.as_str()).unwrap_or(""));
                    }
                    return Ok(0);
                }
                "join" => {
                    let mut uri_arg = String::new();
                    let mut invite_file = String::new();
                    let mut label = String::new();
                    let mut scopes = String::new();
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--invite-file" && i < args.len() {
                            invite_file = args[i].clone();
                            i += 1;
                        } else if a == "--label" && i < args.len() {
                            label = args[i].clone();
                            i += 1;
                        } else if a == "--scopes" && i < args.len() {
                            scopes = args[i].clone();
                            i += 1;
                        } else if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else if a == "-" || (!a.starts_with('-') && uri_arg.is_empty()) {
                            uri_arg = a.clone();
                        } else {
                            return Err(Problem::invalid(format!("unknown mesh join option: {a}")));
                        }
                    }
                    let uri = if !invite_file.is_empty() {
                        read_secret_file(&invite_file)?
                    } else if !uri_arg.is_empty() && uri_arg != "-" {
                        uri_arg
                    } else {
                        let mut buf = String::new();
                        io::stdin()
                            .read_to_string(&mut buf)
                            .map_err(|e| Problem::io(format!("read stdin: {e}")))?;
                        buf.trim().to_string()
                    };
                    let parsed = parse_mesh_join_uri(&uri)?;
                    let mut params = json!({
                        "addr": parsed.addr,
                        "fingerprint": parsed.fp,
                        "invite_id": parsed.invite_id,
                        "secret": parsed.secret,
                    });
                    if !label.is_empty() {
                        params["label"] = json!(label);
                    }
                    if !scopes.is_empty() {
                        params["scopes"] = json!(scopes);
                    }
                    let res = ws_v2_call(&ws, "mesh.join", params, 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        println!(
                            "paired peer_id={} label={} fingerprint={}",
                            res.get("peer_id").and_then(|v| v.as_str()).unwrap_or(""),
                            res.get("label").and_then(|v| v.as_str()).unwrap_or(""),
                            res.get("fingerprint").and_then(|v| v.as_str()).unwrap_or(""),
                        );
                    }
                    return Ok(0);
                }
                "list" | "ls" => {
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else {
                            return Err(Problem::invalid(format!("unknown mesh list option: {a}")));
                        }
                    }
                    let res = ws_v2_call(&ws, "mesh.list", json!({}), 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        let peers = res.get("peers").and_then(|v| v.as_array());
                        match peers {
                            Some(arr) if !arr.is_empty() => {
                                for p in arr {
                                    println!(
                                        "{}\t{}\t{}\t{}",
                                        p.get("peer_id").and_then(|v| v.as_str()).unwrap_or(""),
                                        p.get("label").and_then(|v| v.as_str()).unwrap_or(""),
                                        if p.get("active").and_then(|v| v.as_bool()).unwrap_or(false) {
                                            "active"
                                        } else {
                                            "revoked"
                                        },
                                        p.get("short_id").and_then(|v| v.as_str()).unwrap_or(""),
                                    );
                                }
                            }
                            _ => println!("no mesh peers"),
                        }
                    }
                    return Ok(0);
                }
                "revoke" => {
                    let mut target = String::new();
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else if !a.starts_with('-') && target.is_empty() {
                            target = a.clone();
                        } else {
                            return Err(Problem::invalid(format!("unknown mesh revoke option: {a}")));
                        }
                    }
                    if target.is_empty() {
                        return Err(Problem::invalid("mesh revoke requires <peer_id_or_fp>"));
                    }
                    let res = ws_v2_call(&ws, "mesh.revoke", json!({"peer_id": target}), 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        println!(
                            "revoked={} peer_id={target}",
                            res.get("revoked").and_then(|v| v.as_bool()).unwrap_or(false)
                        );
                    }
                    return Ok(0);
                }
                "ping" => {
                    let mut peer_id = String::new();
                    let mut addr = String::new();
                    let mut fp = String::new();
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--addr" && i < args.len() {
                            addr = args[i].clone();
                            i += 1;
                        } else if (a == "--fp" || a == "--fingerprint") && i < args.len() {
                            fp = args[i].clone();
                            i += 1;
                        } else if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else if !a.starts_with('-') && peer_id.is_empty() {
                            peer_id = a.clone();
                        } else {
                            return Err(Problem::invalid(format!("unknown mesh ping option: {a}")));
                        }
                    }
                    let mut params = json!({});
                    if !peer_id.is_empty() {
                        params["peer_id"] = json!(peer_id);
                    }
                    if !addr.is_empty() {
                        params["addr"] = json!(addr);
                    }
                    if !fp.is_empty() {
                        params["fingerprint"] = json!(fp);
                    }
                    let res = ws_v2_call(&ws, "mesh.ping", params, 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        println!(
                            "pong peer_id={} fingerprint={}",
                            res.get("peer_id").and_then(|v| v.as_str()).unwrap_or(""),
                            res.get("fingerprint").and_then(|v| v.as_str()).unwrap_or(""),
                        );
                    }
                    return Ok(0);
                }
                "publish-release" => {
                    let mut binary_path = String::new();
                    let mut manifest_path = String::new();
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else if !a.starts_with('-') && binary_path.is_empty() {
                            binary_path = a.clone();
                        } else if !a.starts_with('-') && manifest_path.is_empty() {
                            manifest_path = a.clone();
                        } else {
                            return Err(Problem::invalid(format!(
                                "unknown mesh publish-release option: {a}"
                            )));
                        }
                    }
                    if binary_path.is_empty() || manifest_path.is_empty() {
                        return Err(Problem::invalid(
                            "mesh publish-release requires <binary_path> <manifest_path>",
                        ));
                    }
                    let cwd = std::env::current_dir().unwrap_or_else(|_| PathBuf::from("."));
                    let abs_bin = if Path::new(&binary_path).is_absolute() {
                        PathBuf::from(&binary_path)
                    } else {
                        cwd.join(&binary_path)
                    };
                    let abs_man = if Path::new(&manifest_path).is_absolute() {
                        PathBuf::from(&manifest_path)
                    } else {
                        cwd.join(&manifest_path)
                    };
                    let res = ws_v2_call(
                        &ws,
                        "mesh.publish_release",
                        json!({
                            "binary_path": abs_bin.to_string_lossy(),
                            "manifest_path": abs_man.to_string_lossy(),
                        }),
                        60,
                        None,
                    )?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        let m = res.get("manifest").cloned().unwrap_or(Value::Null);
                        println!(
                            "published version={} seq={} sha256={} notified_peers={}",
                            m.get("version").and_then(|v| v.as_str()).unwrap_or(""),
                            m.get("release_seq").and_then(|v| v.as_u64()).unwrap_or(0),
                            m.get("sha256").and_then(|v| v.as_str()).unwrap_or(""),
                            res.get("notified_peers").and_then(|v| v.as_u64()).unwrap_or(0),
                        );
                    }
                    return Ok(0);
                }
                "sync-release" => {
                    let mut peer_addr = String::new();
                    let mut fp = String::new();
                    let mut peer_id = String::new();
                    let mut channel = String::new();
                    let mut apply = false;
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if (a == "--peer" || a == "--addr") && i < args.len() {
                            peer_addr = args[i].clone();
                            i += 1;
                        } else if (a == "--fp" || a == "--fingerprint") && i < args.len() {
                            fp = args[i].clone();
                            i += 1;
                        } else if a == "--peer-id" && i < args.len() {
                            peer_id = args[i].clone();
                            i += 1;
                        } else if a == "--channel" && i < args.len() {
                            channel = args[i].clone();
                            i += 1;
                        } else if a == "--apply" {
                            apply = true;
                        } else if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else {
                            return Err(Problem::invalid(format!("unknown mesh sync-release option: {a}")));
                        }
                    }
                    let mut params = json!({});
                    if !peer_addr.is_empty() {
                        params["peer_addr"] = json!(peer_addr);
                    }
                    if !fp.is_empty() {
                        params["peer_fingerprint"] = json!(fp);
                    }
                    if !peer_id.is_empty() {
                        params["peer_id"] = json!(peer_id);
                    }
                    if !channel.is_empty() {
                        params["channel"] = json!(channel);
                    }
                    if apply {
                        params["apply"] = json!(true);
                    }
                    let res = ws_v2_call(&ws, "mesh.sync_release", params, 60, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        print!(
                            "status={} mode={}",
                            res.get("status").and_then(|v| v.as_str()).unwrap_or(""),
                            res.get("auto_update_mode").and_then(|v| v.as_str()).unwrap_or(""),
                        );
                        if let Some(m) = res.get("manifest").filter(|v| v.is_object()) {
                            print!(
                                " seq={} version={} sha256={}",
                                m.get("release_seq").and_then(|v| v.as_u64()).unwrap_or(0),
                                m.get("version").and_then(|v| v.as_str()).unwrap_or(""),
                                m.get("sha256").and_then(|v| v.as_str()).unwrap_or(""),
                            );
                        }
                        println!();
                    }
                    return Ok(0);
                }
                "update-status" => {
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else {
                            return Err(Problem::invalid(format!("unknown mesh update-status option: {a}")));
                        }
                    }
                    let res = ws_v2_call(&ws, "mesh.update_status", json!({}), 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        println!("auto_update_mode={}", res.get("auto_update_mode").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("channel={}", res.get("channel").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("current_version={}", res.get("current_version").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("current_sha256={}", res.get("current_sha256").and_then(|v| v.as_str()).unwrap_or(""));
                        println!("release_root={}", res.get("release_root").and_then(|v| v.as_str()).unwrap_or(""));
                        if let Some(m) = res.get("staged_latest").and_then(|v| v.get("manifest")) {
                            println!(
                                "staged_latest=seq:{} version:{} sha256:{}",
                                m.get("release_seq").and_then(|v| v.as_u64()).unwrap_or(0),
                                m.get("version").and_then(|v| v.as_str()).unwrap_or(""),
                                m.get("sha256").and_then(|v| v.as_str()).unwrap_or(""),
                            );
                        }
                    }
                    return Ok(0);
                }
                "config-publish" => {
                    let mut bundle_path = String::new();
                    let mut force = false;
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--force" || a == "--force-resolve" {
                            force = true;
                        } else if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else if !a.starts_with('-') && bundle_path.is_empty() {
                            bundle_path = a.clone();
                        } else {
                            return Err(Problem::invalid(format!(
                                "unknown mesh config-publish option: {a}"
                            )));
                        }
                    }
                    if bundle_path.is_empty() {
                        return Err(Problem::invalid("mesh config-publish requires <bundle.json>"));
                    }
                    let raw = read_text_file_capped(&bundle_path, 4 * 1024 * 1024)?;
                    let res = ws_v2_call(
                        &ws,
                        "mesh.config_publish",
                        json!({"bundle_json": raw, "force_resolve": force}),
                        30,
                        None,
                    )?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        print!(
                            "status={} applied={}",
                            res.get("status").and_then(|v| v.as_str()).unwrap_or(""),
                            res.get("applied").and_then(|v| v.as_bool()).unwrap_or(false),
                        );
                        if let Some(ns) = res.get("namespace").and_then(|v| v.as_str()) {
                            print!(
                                " ns={ns} rev={}",
                                res.get("revision").and_then(|v| v.as_u64()).unwrap_or(0)
                            );
                        }
                        println!();
                    }
                    return Ok(0);
                }
                "config-sync" => {
                    let mut peer_addr = String::new();
                    let mut fp = String::new();
                    let mut peer_id = String::new();
                    let mut ns = String::new();
                    let mut force = false;
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if (a == "--peer" || a == "--addr") && i < args.len() {
                            peer_addr = args[i].clone();
                            i += 1;
                        } else if (a == "--fp" || a == "--fingerprint") && i < args.len() {
                            fp = args[i].clone();
                            i += 1;
                        } else if a == "--peer-id" && i < args.len() {
                            peer_id = args[i].clone();
                            i += 1;
                        } else if (a == "--ns" || a == "--namespace") && i < args.len() {
                            ns = args[i].clone();
                            i += 1;
                        } else if a == "--force" || a == "--force-resolve" {
                            force = true;
                        } else if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else {
                            return Err(Problem::invalid(format!("unknown mesh config-sync option: {a}")));
                        }
                    }
                    let mut params = json!({});
                    if !peer_addr.is_empty() {
                        params["peer_addr"] = json!(peer_addr);
                    }
                    if !fp.is_empty() {
                        params["peer_fingerprint"] = json!(fp);
                    }
                    if !peer_id.is_empty() {
                        params["peer_id"] = json!(peer_id);
                    }
                    if !ns.is_empty() {
                        params["namespace"] = json!(ns);
                    }
                    if force {
                        params["force_resolve"] = json!(true);
                    }
                    let res = ws_v2_call(&ws, "mesh.config_sync", params, 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else if let Some(arr) = res.get("results").and_then(|v| v.as_array()) {
                        for it in arr {
                            println!(
                                "{}\tstatus={}\tapplied={}",
                                it.get("namespace").and_then(|v| v.as_str()).unwrap_or(""),
                                it.get("status").and_then(|v| v.as_str()).unwrap_or(""),
                                it.get("applied").and_then(|v| v.as_bool()).unwrap_or(false),
                            );
                        }
                    } else {
                        println!("{}", serde_json::to_string(&res).unwrap_or_default());
                    }
                    return Ok(0);
                }
                "config-status" => {
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else {
                            return Err(Problem::invalid(format!("unknown mesh config-status option: {a}")));
                        }
                    }
                    let res = ws_v2_call(&ws, "mesh.config_status", json!({}), 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        println!(
                            "sync_enabled={}",
                            res.get("sync_enabled").and_then(|v| v.as_bool()).unwrap_or(true)
                        );
                        if let Some(obj) = res.get("namespaces").and_then(|v| v.as_object()) {
                            for (ns, info) in obj {
                                println!(
                                    "{ns}\tactive={}\trev={}",
                                    info.get("active").and_then(|v| v.as_bool()).unwrap_or(false),
                                    info.get("revision").and_then(|v| v.as_u64()).unwrap_or(0),
                                );
                            }
                        }
                    }
                    return Ok(0);
                }
                "config-rollback" => {
                    let mut ns = String::new();
                    let mut json_out = false;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--json" {
                            json_out = true;
                        } else if a == "--ws-socket" && i < args.len() {
                            ws = PathBuf::from(&args[i]);
                            i += 1;
                        } else if !a.starts_with('-') && ns.is_empty() {
                            ns = a.clone();
                        } else {
                            return Err(Problem::invalid(format!(
                                "unknown mesh config-rollback option: {a}"
                            )));
                        }
                    }
                    if ns.is_empty() {
                        return Err(Problem::invalid("mesh config-rollback requires <namespace>"));
                    }
                    let res = ws_v2_call(&ws, "mesh.config_rollback", json!({"namespace": ns}), 30, None)?;
                    if json_out {
                        println!("{}", serde_json::to_string_pretty(&res).unwrap_or_default());
                    } else {
                        println!(
                            "rolled_back={} ns={ns} rev={}",
                            res.get("rolled_back").and_then(|v| v.as_bool()).unwrap_or(false),
                            res.get("revision").and_then(|v| v.as_u64()).unwrap_or(0),
                        );
                    }
                    return Ok(0);
                }
                _ => return Err(Problem::invalid(usage_text())),
            }
        }
        "activity" => {
            if i != args.len() {
                return Err(Problem::invalid(usage_text()));
            }
            let obs_path = PathBuf::from(format!("{}.activity", sock_path.display()));
            let observer = connect_unix_local(&obs_path, 3000)?;
            let mut data = Vec::new();
            let mut block = [0u8; 4096];
            while data.len() < 128 * 1024 && !data.ends_with(b"\n") {
                let mut pfd = libc::pollfd {
                    fd: observer.as_raw_fd(),
                    events: libc::POLLIN,
                    revents: 0,
                };
                let r = unsafe { libc::poll(&mut pfd, 1, 3000) };
                if r <= 0 {
                    break;
                }
                let n = unsafe {
                    libc::read(
                        observer.as_raw_fd(),
                        block.as_mut_ptr().cast::<libc::c_void>(),
                        block.len(),
                    )
                };
                if n <= 0 {
                    break;
                }
                data.extend_from_slice(&block[..n as usize]);
            }
            let s = String::from_utf8(data)
                .map_err(|_| Problem::invalid("incomplete activity snapshot"))?;
            if !s.ends_with('\n') || serde_json::from_str::<Value>(&s).is_err() {
                return Err(Problem::invalid("incomplete activity snapshot"));
            }
            print!("{s}");
            return Ok(0);
        }
        _ => {}
    }

    // IPC-backed commands
    if cmd == "connect" {
        let fd = connect_unix_local(&sock_path, 0)?;
        return Ok(stdio_connect_bridge(fd.as_raw_fd()));
    }

    let mut client = IpcClient::connect(&sock_path, 0)?;
    let hello_ver = if cmd == "fleet" {
        WIRE_V5_SERVER_REVISION
    } else {
        PROTOCOL_VERSION
    };
    let w = match client.call(
        Message::Hello(Hello {
            version: hello_ver,
            client_name: "side2ctl".into(),
        }),
        10_000,
    )? {
        Message::Welcome(w) => w,
        _ => return Err(Problem::invalid("unexpected reply to Hello")),
    };

    match cmd.as_str() {
        "status" => {
            let ws = match client.call(Message::WorkspaceGet(WorkspaceGet {}), 10_000)? {
                Message::WorkspaceState(ws) => ws,
                _ => return Err(Problem::invalid("unexpected reply to WorkspaceGet")),
            };
            println!(
                "daemon {}  spaces {}  tabs {}  terminals {}  buffers {}  layout rev {}",
                w.daemon_id.0,
                ws.spaces.len(),
                ws.tabs.len(),
                w.terminals.len(),
                w.buffers.len(),
                w.layout.layout_rev
            );
        }
        "buf-list" => {
            for b in &w.buffers {
                println!(
                    "{} rev {} {}{}",
                    b.buffer_id.0,
                    b.buffer_rev.0,
                    if b.dirty { "modified " } else { "" },
                    b.path
                );
            }
        }
        "term-list" => {
            for t in &w.terminals {
                println!(
                    "{} {}x{} {}",
                    t.session_id.0,
                    t.cols,
                    t.rows,
                    if t.alive { "running" } else { "exited" }
                );
            }
        }
        "term-new" => {
            let argv: Vec<String> = args[i..].to_vec();
            let created = match client.call(
                Message::TerminalCreate(TerminalCreate {
                    cols: 80,
                    rows: 24,
                    cwd: String::new(),
                    argv,
                }),
                10_000,
            )? {
                Message::TerminalCreated(c) => c,
                _ => return Err(Problem::invalid("unexpected reply to TerminalCreate")),
            };
            println!("{}", created.session_id.0);
        }
        "term-rename" => {
            if i >= args.len() {
                return Err(Problem::invalid("term-rename requires <session_id> [name]"));
            }
            let sid: u64 = args[i]
                .parse()
                .map_err(|_| Problem::invalid("invalid session_id"))?;
            let name = args[i + 1..].join(" ");
            let _ = client.call(
                Message::TerminalRename(TerminalRename {
                    session_id: SessionId(sid),
                    name,
                }),
                10_000,
            )?;
            println!("ok");
        }
        "buf-open" => {
            let path = args.get(i).cloned().unwrap_or_default();
            let snap = match client.call(Message::BufferOpen(BufferOpen { path }), 10_000)? {
                Message::BufferSnapshot(s) => s,
                _ => return Err(Problem::invalid("unexpected reply to BufferOpen")),
            };
            println!("{}", snap.buffer_id.0);
        }
        "space" => {
            if i >= args.len() {
                return Err(Problem::invalid(usage_text()));
            }
            let sub = args[i].as_str();
            i += 1;
            match sub {
                "ls" => {
                    let ws = match client.call(Message::WorkspaceGet(WorkspaceGet {}), 10_000)? {
                        Message::WorkspaceState(ws) => ws,
                        _ => return Err(Problem::invalid("unexpected reply")),
                    };
                    for sp in &ws.spaces {
                        println!(
                            "{}\t{}\t{}\ttabs={}{}",
                            sp.space_id.0,
                            sp.name,
                            sp.cwd,
                            sp.tab_order.len(),
                            if sp.space_id == ws.active_space_id { "\t*" } else { "" }
                        );
                    }
                }
                "new" => {
                    if i >= args.len() {
                        return Err(Problem::invalid("space new requires <name>"));
                    }
                    let name = args[i].clone();
                    i += 1;
                    let mut cwd = std::env::current_dir()
                        .map(|p| p.to_string_lossy().into_owned())
                        .unwrap_or_else(|_| ".".into());
                    let mut labels = Vec::new();
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--cwd" && i < args.len() {
                            cwd = args[i].clone();
                            i += 1;
                        } else if a == "--label" && i < args.len() {
                            let kv = &args[i];
                            i += 1;
                            let (k, v) = match kv.find('=') {
                                Some(eq) => (kv[..eq].to_string(), kv[eq + 1..].to_string()),
                                None => (kv.clone(), String::new()),
                            };
                            labels.push(Label { key: k, value: v });
                        } else {
                            return Err(Problem::invalid(format!("unknown option: {a}")));
                        }
                    }
                    let sp = match client.call(
                        Message::SpaceCreate(SpaceCreate {
                            name,
                            cwd,
                            labels,
                            meta_json: String::new(),
                        }),
                        10_000,
                    )? {
                        Message::SpaceState(sp) => sp,
                        _ => return Err(Problem::invalid("unexpected reply to SpaceCreate")),
                    };
                    println!("{}", sp.space_id.0);
                }
                "rm" => {
                    if i >= args.len() {
                        return Err(Problem::invalid("space rm requires <id>"));
                    }
                    let id: u64 = args[i].parse().map_err(|_| Problem::invalid("invalid space id"))?;
                    let _ = client.call(Message::SpaceDelete(SpaceDelete { space_id: SpaceId(id) }), 10_000)?;
                }
                _ => return Err(Problem::invalid(usage_text())),
            }
        }
        "tab" => {
            if i >= args.len() {
                return Err(Problem::invalid(usage_text()));
            }
            let sub = args[i].as_str();
            i += 1;
            match sub {
                "ls" => {
                    let mut filter_space = 0u64;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--space" && i < args.len() {
                            filter_space = args[i]
                                .parse()
                                .map_err(|_| Problem::invalid("invalid --space"))?;
                            i += 1;
                        } else {
                            return Err(Problem::invalid(format!("unknown option: {a}")));
                        }
                    }
                    let ws = match client.call(Message::WorkspaceGet(WorkspaceGet {}), 10_000)? {
                        Message::WorkspaceState(ws) => ws,
                        _ => return Err(Problem::invalid("unexpected reply")),
                    };
                    for t in &ws.tabs {
                        if filter_space != 0 && t.space_id.0 != filter_space {
                            continue;
                        }
                        println!("{}\tspace={}\t{}\tnodes={}", t.tab_id.0, t.space_id.0, t.title, t.nodes.len());
                    }
                }
                "new" => {
                    let mut sid = SpaceId(0);
                    let mut title = "Shell".to_string();
                    let mut cwd = std::env::current_dir()
                        .map(|p| p.to_string_lossy().into_owned())
                        .unwrap_or_else(|_| ".".into());
                    let mut cmd_argv = Vec::new();
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--space" && i < args.len() {
                            sid = SpaceId(args[i].parse().map_err(|_| Problem::invalid("invalid --space"))?);
                            i += 1;
                        } else if a == "--title" && i < args.len() {
                            title = args[i].clone();
                            i += 1;
                        } else if a == "--cwd" && i < args.len() {
                            cwd = args[i].clone();
                            i += 1;
                        } else if a == "--cmd" {
                            cmd_argv.extend_from_slice(&args[i..]);
                            break;
                        } else {
                            return Err(Problem::invalid(format!("unknown option: {a}")));
                        }
                    }
                    let ws = match client.call(Message::WorkspaceGet(WorkspaceGet {}), 10_000)? {
                        Message::WorkspaceState(ws) => ws,
                        _ => return Err(Problem::invalid("unexpected reply")),
                    };
                    if sid.0 == 0 {
                        if ws.active_space_id.0 != 0 {
                            sid = ws.active_space_id;
                        } else if let Some(first) = ws.spaces.first() {
                            sid = first.space_id;
                        } else {
                            let sp = match client.call(
                                Message::SpaceCreate(SpaceCreate {
                                    name: "default".into(),
                                    cwd: cwd.clone(),
                                    labels: Vec::new(),
                                    meta_json: String::new(),
                                }),
                                10_000,
                            )? {
                                Message::SpaceState(sp) => sp,
                                _ => return Err(Problem::invalid("unexpected reply")),
                            };
                            sid = sp.space_id;
                        }
                    }
                    let term_id = match client.call(
                        Message::TerminalCreate(TerminalCreate {
                            cols: 80,
                            rows: 24,
                            cwd: cwd.clone(),
                            argv: cmd_argv.clone(),
                        }),
                        10_000,
                    )? {
                        Message::TerminalCreated(c) => c.session_id,
                        _ => return Err(Problem::invalid("unexpected reply")),
                    };
                    let leaf = SplitNode {
                        is_split: false,
                        vertical: false,
                        ratio_milli: 500,
                        first: 0,
                        second: 0,
                        kind: PaneKind::Terminal,
                        session_id: term_id,
                        buffer_id: Default::default(),
                        pane_name: String::new(),
                        keep: KeepSpec {
                            enabled: true,
                            template_name: "shell".into(),
                            cwd,
                            argv: cmd_argv,
                            harness: String::new(),
                            external_session_id: String::new(),
                        },
                    };
                    let tab = match client.call(
                        Message::TabCreate(TabCreate {
                            space_id: sid,
                            title,
                            pinned: false,
                            nodes: vec![leaf],
                            labels: Vec::new(),
                            meta_json: String::new(),
                        }),
                        10_000,
                    )? {
                        Message::TabState(t) => t,
                        _ => return Err(Problem::invalid("unexpected reply")),
                    };
                    let _ = client.call(
                        Message::TabSelect(TabSelect {
                            space_id: sid,
                            tab_id: tab.tab_id,
                        }),
                        10_000,
                    )?;
                    println!("{}", tab.tab_id.0);
                }
                "close" => {
                    if i >= args.len() {
                        return Err(Problem::invalid("tab close requires <id>"));
                    }
                    let tid: u64 = args[i].parse().map_err(|_| Problem::invalid("invalid tab id"))?;
                    let _ = client.call(Message::TabClose(TabClose { tab_id: TabId(tid) }), 10_000)?;
                }
                _ => return Err(Problem::invalid(usage_text())),
            }
        }
        "shell" => {
            if i >= args.len() {
                return Err(Problem::invalid(usage_text()));
            }
            let sub = args[i].as_str();
            i += 1;
            if sub == "add" || sub == "close" {
                let want = WIRE_CAP_TAB_UPDATE_IF_REVISION | WIRE_CAP_WORKSPACE_EDITS;
                let caps = if w.version >= WIRE_V5_SERVER_REVISION {
                    match client.call(
                        Message::ClientNegotiate(ClientNegotiate {
                            capabilities: want,
                            min_frame_interval_ms: 0,
                            max_queued_bytes: 0,
                            resume_event_seq: 0,
                        }),
                        10_000,
                    )? {
                        Message::ServerCapabilities(sc) => sc.capabilities,
                        _ => 0,
                    }
                } else {
                    0
                };
                if (caps & want) != want {
                    return Err(Problem::invalid("daemon lacks revision-checked workspace edits"));
                }
            }
            match sub {
                "add" => {
                    let mut tid = TabId(0);
                    let mut name = String::new();
                    let mut cwd = String::new();
                    let mut cmd_argv = Vec::new();
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--tab" && i < args.len() {
                            tid = TabId(args[i].parse().map_err(|_| Problem::invalid("invalid --tab"))?);
                            i += 1;
                        } else if (a == "--name" || a == "--title") && i < args.len() {
                            name = args[i].clone();
                            i += 1;
                        } else if a == "--cwd" && i < args.len() {
                            cwd = args[i].clone();
                            i += 1;
                        } else if a == "--cmd" {
                            cmd_argv.extend_from_slice(&args[i..]);
                            break;
                        } else {
                            return Err(Problem::invalid(format!("unknown option: {a}")));
                        }
                    }
                    let ws = match client.call(Message::WorkspaceGet(WorkspaceGet {}), 10_000)? {
                        Message::WorkspaceState(ws) => ws,
                        _ => return Err(Problem::invalid("unexpected reply")),
                    };
                    let target = if tid.0 != 0 {
                        ws.tabs
                            .iter()
                            .find(|t| t.tab_id == tid)
                            .ok_or_else(|| Problem::missing(format!("unknown tab: {}", tid.0)))?
                    } else {
                        let sp = ws
                            .spaces
                            .iter()
                            .find(|s| s.space_id == ws.active_space_id)
                            .or_else(|| ws.spaces.first());
                        sp.and_then(|s| ws.tabs.iter().find(|t| t.tab_id == s.active_tab_id))
                            .or_else(|| ws.tabs.first())
                            .ok_or_else(|| Problem::invalid("shell add requires --tab <id>"))?
                    };
                    if cwd.is_empty() {
                        if let Some(sp) = ws
                            .spaces
                            .iter()
                            .find(|s| s.space_id == target.space_id && !s.cwd.is_empty())
                        {
                            cwd = sp.cwd.clone();
                        }
                    }
                    if cwd.is_empty() {
                        cwd = std::env::current_dir()
                            .map(|p| p.to_string_lossy().into_owned())
                            .unwrap_or_else(|_| ".".into());
                    }
                    let tab = match client.call(
                        Message::TabAddShellIfRevision(TabAddShellIfRevision {
                            workspace_rev: ws.workspace_rev,
                            tab_id: target.tab_id,
                            cols: 80,
                            rows: 24,
                            pane_name: name,
                            keep: KeepSpec {
                                enabled: cmd_argv.is_empty(),
                                template_name: if cmd_argv.is_empty() { "shell".into() } else { String::new() },
                                cwd,
                                argv: cmd_argv,
                                harness: String::new(),
                                external_session_id: String::new(),
                            },
                        }),
                        10_000,
                    )? {
                        Message::TabState(t) => t,
                        _ => return Err(Problem::invalid("unexpected reply")),
                    };
                    let idx = tab.active_leaf as usize;
                    let sid = tab
                        .nodes
                        .get(idx)
                        .map(|n| n.session_id.0)
                        .ok_or_else(|| Problem::invalid("empty tab after shell add"))?;
                    println!("{sid}");
                }
                "ls" => {
                    let mut filter_tab = 0u64;
                    while i < args.len() {
                        let a = &args[i];
                        i += 1;
                        if a == "--tab" && i < args.len() {
                            filter_tab = args[i].parse().map_err(|_| Problem::invalid("invalid --tab"))?;
                            i += 1;
                        } else {
                            return Err(Problem::invalid(format!("unknown option: {a}")));
                        }
                    }
                    let ws = match client.call(Message::WorkspaceGet(WorkspaceGet {}), 10_000)? {
                        Message::WorkspaceState(ws) => ws,
                        _ => return Err(Problem::invalid("unexpected reply")),
                    };
                    let terms = match client.call(Message::TerminalList(TerminalList {}), 10_000)? {
                        Message::TerminalListing(l) => l,
                        _ => return Err(Problem::invalid("unexpected reply")),
                    };
                    let mut alive_map = BTreeMap::new();
                    for t in &terms.terminals {
                        alive_map.insert(t.session_id, t.alive);
                    }
                    for t in &ws.tabs {
                        if filter_tab != 0 && t.tab_id.0 != filter_tab {
                            continue;
                        }
                        let mut flat = t.clone();
                        flatten_tab_nodes(&mut flat);
                        for (idx, n) in flat.nodes.iter().enumerate() {
                            if n.kind != PaneKind::Terminal {
                                continue;
                            }
                            let alive = alive_map.get(&n.session_id).copied().unwrap_or(false);
                            let label = if !n.pane_name.is_empty() {
                                &n.pane_name
                            } else {
                                &flat.title
                            };
                            println!(
                                "{}\ttab={}\tindex={idx}\tactive={}\talive={}\t{label}",
                                n.session_id.0,
                                flat.tab_id.0,
                                if idx as u32 == flat.active_leaf { 1 } else { 0 },
                                if alive { 1 } else { 0 },
                            );
                        }
                    }
                }
                "rename" => {
                    if i >= args.len() {
                        return Err(Problem::invalid("shell rename requires <id> [name]"));
                    }
                    let sid: u64 = args[i].parse().map_err(|_| Problem::invalid("invalid session id"))?;
                    let name = args[i + 1..].join(" ");
                    let _ = client.call(
                        Message::TerminalRename(TerminalRename {
                            session_id: SessionId(sid),
                            name,
                        }),
                        10_000,
                    )?;
                }
                "close" => {
                    if i >= args.len() {
                        return Err(Problem::invalid("shell close requires <id>"));
                    }
                    let sid = SessionId(args[i].parse().map_err(|_| Problem::invalid("invalid session id"))?);
                    let ws = match client.call(Message::WorkspaceGet(WorkspaceGet {}), 10_000)? {
                        Message::WorkspaceState(ws) => ws,
                        _ => return Err(Problem::invalid("unexpected reply")),
                    };
                    for t in &ws.tabs {
                        let mut flat = t.clone();
                        flatten_tab_nodes(&mut flat);
                        if let Some(found) = flat
                            .nodes
                            .iter()
                            .position(|n| n.kind == PaneKind::Terminal && n.session_id == sid)
                        {
                            flat.nodes.remove(found);
                            if flat.nodes.is_empty() {
                                let _ = client.call(
                                    Message::TabCloseIfRevision(TabCloseIfRevision {
                                        workspace_rev: ws.workspace_rev,
                                        tab_id: flat.tab_id,
                                    }),
                                    10_000,
                                )?;
                            } else {
                                let mut next_active = flat.active_leaf;
                                if next_active > found as u32 {
                                    next_active -= 1;
                                } else if next_active as usize >= flat.nodes.len() {
                                    next_active = (flat.nodes.len() - 1) as u32;
                                }
                                let _ = client.call(
                                    Message::TabUpdateIfRevision(TabUpdateIfRevision {
                                        workspace_rev: ws.workspace_rev,
                                        update: TabUpdate {
                                            tab_id: flat.tab_id,
                                            title: flat.title,
                                            pinned: flat.pinned,
                                            active_leaf: next_active,
                                            nodes: flat.nodes,
                                            labels: flat.labels,
                                            meta_json: flat.meta_json,
                                        },
                                    }),
                                    10_000,
                                )?;
                            }
                            break;
                        }
                    }
                    let _ = client.call(
                        Message::TerminalClose(TerminalClose {
                            session_id: sid,
                            signal: libc::SIGHUP,
                        }),
                        10_000,
                    );
                }
                _ => return Err(Problem::invalid(usage_text())),
            }
        }
        "run" => {
            let mut sid = SpaceId(0);
            let mut cwd = std::env::current_dir()
                .map(|p| p.to_string_lossy().into_owned())
                .unwrap_or_else(|_| ".".into());
            let mut title = String::new();
            let mut labels = Vec::new();
            let mut keep = false;
            let mut bg = false;
            let mut cmd_argv = Vec::new();
            while i < args.len() {
                let a = &args[i];
                if a == "--" {
                    cmd_argv.extend_from_slice(&args[i + 1..]);
                    break;
                } else if a == "--space" && i + 1 < args.len() {
                    sid = SpaceId(args[i + 1].parse().map_err(|_| Problem::invalid("invalid --space"))?);
                    i += 2;
                } else if a == "--cwd" && i + 1 < args.len() {
                    cwd = args[i + 1].clone();
                    i += 2;
                } else if a == "--title" && i + 1 < args.len() {
                    title = args[i + 1].clone();
                    i += 2;
                } else if a == "--label" && i + 1 < args.len() {
                    let kv = &args[i + 1];
                    let (k, v) = match kv.find('=') {
                        Some(eq) => (kv[..eq].to_string(), kv[eq + 1..].to_string()),
                        None => (kv.clone(), String::new()),
                    };
                    labels.push(Label { key: k, value: v });
                    i += 2;
                } else if a == "--keep" {
                    keep = true;
                    i += 1;
                } else if a == "--bg" {
                    bg = true;
                    i += 1;
                } else {
                    cmd_argv.extend_from_slice(&args[i..]);
                    break;
                }
            }
            if cmd_argv.is_empty() {
                return Err(Problem::invalid("run requires <cmd...>"));
            }
            if title.is_empty() {
                title = Path::new(&cmd_argv[0])
                    .file_name()
                    .map(|n| n.to_string_lossy().into_owned())
                    .unwrap_or_else(|| cmd_argv[0].clone());
            }
            let term_id = match client.call(
                Message::TerminalCreate(TerminalCreate {
                    cols: 80,
                    rows: 24,
                    cwd: cwd.clone(),
                    argv: cmd_argv.clone(),
                }),
                10_000,
            )? {
                Message::TerminalCreated(c) => c.session_id,
                _ => return Err(Problem::invalid("unexpected reply")),
            };
            let ws = match client.call(Message::WorkspaceGet(WorkspaceGet {}), 10_000)? {
                Message::WorkspaceState(ws) => ws,
                _ => return Err(Problem::invalid("unexpected reply")),
            };
            if sid.0 == 0 {
                if ws.active_space_id.0 != 0 {
                    sid = ws.active_space_id;
                } else if let Some(first) = ws.spaces.first() {
                    sid = first.space_id;
                }
            }
            if sid.0 != 0 {
                let leaf = SplitNode {
                    is_split: false,
                    vertical: false,
                    ratio_milli: 500,
                    first: 0,
                    second: 0,
                    kind: PaneKind::Terminal,
                    session_id: term_id,
                    buffer_id: Default::default(),
                    pane_name: String::new(),
                    keep: KeepSpec {
                        enabled: keep,
                        template_name: title.clone(),
                        cwd,
                        argv: cmd_argv,
                        harness: String::new(),
                        external_session_id: String::new(),
                    },
                };
                let tab = match client.call(
                    Message::TabCreate(TabCreate {
                        space_id: sid,
                        title,
                        pinned: false,
                        nodes: vec![leaf],
                        labels,
                        meta_json: String::new(),
                    }),
                    10_000,
                )? {
                    Message::TabState(t) => t,
                    _ => return Err(Problem::invalid("unexpected reply")),
                };
                if !bg {
                    let _ = client.call(
                        Message::TabSelect(TabSelect {
                            space_id: sid,
                            tab_id: tab.tab_id,
                        }),
                        10_000,
                    )?;
                }
            }
            println!("{}", term_id.0);
        }
        "read" => {
            if i >= args.len() {
                return Err(Problem::invalid("read requires <session_id>"));
            }
            let sid = SessionId(args[i].parse().map_err(|_| Problem::invalid("invalid session_id"))?);
            i += 1;
            let mut lines = 0u32;
            while i < args.len() {
                let a = &args[i];
                i += 1;
                if a == "--lines" && i < args.len() {
                    lines = args[i].parse().map_err(|_| Problem::invalid("invalid --lines"))?;
                    i += 1;
                } else {
                    return Err(Problem::invalid(format!("unknown option: {a}")));
                }
            }
            let screen = match client.call(
                Message::TerminalAttach(TerminalAttach {
                    session_id: sid,
                    last_seen_generation: Default::default(),
                }),
                10_000,
            )? {
                Message::TerminalFrame(f) => f,
                _ => return Err(Problem::invalid("unexpected reply to TerminalAttach")),
            };
            if lines > 0 {
                let count = match client.call(
                    Message::TerminalScrollbackRead(TerminalScrollbackRead {
                        session_id: sid,
                        start_row: 0,
                        max_rows: 1,
                    }),
                    10_000,
                )? {
                    Message::ScrollbackRows(r) => r.total,
                    _ => 0,
                };
                let n = (lines as u64).min(count) as u32;
                if n > 0 {
                    if let Message::ScrollbackRows(hist) = client.call(
                        Message::TerminalScrollbackRead(TerminalScrollbackRead {
                            session_id: sid,
                            start_row: (count - n as u64) as u32,
                            max_rows: n,
                        }),
                        10_000,
                    )? {
                        for r in &hist.rows {
                            println!("{}", row_plain(r));
                        }
                    }
                }
            }
            for r in &screen.changed {
                println!("{}", row_plain(r));
            }
        }
        "send" => {
            let mut safe = false;
            let mut force = false;
            while i < args.len() && args[i].starts_with("--") {
                let a = &args[i];
                i += 1;
                if a == "--safe" {
                    safe = true;
                } else if a == "--force" {
                    force = true;
                } else {
                    return Err(Problem::invalid(format!("unknown send option: {a}")));
                }
            }
            if i + 1 >= args.len() {
                return Err(Problem::invalid("send requires <session_id> <text>"));
            }
            let sid = SessionId(args[i].parse().map_err(|_| Problem::invalid("invalid session_id"))?);
            let text = args[i + 1..].join(" ");
            if safe && !force {
                let agents = match client.call(Message::AgentStatusList(AgentStatusList {}), 10_000)? {
                    Message::AgentStatusListing(l) => l,
                    _ => return Err(Problem::invalid("unexpected reply")),
                };
                let st = agents
                    .items
                    .iter()
                    .find(|a| a.session_id == sid)
                    .map(|a| a.state)
                    .unwrap_or(AgentState::Unknown);
                if matches!(st, AgentState::Blocked | AgentState::Unknown | AgentState::Exited) {
                    eprintln!(
                        "side2ctl: refusing --safe send to session {} in state {} (pass --force to override)",
                        sid.0,
                        agent_state_name(st)
                    );
                    return Ok(2);
                }
            }
            let _ = client.call(
                Message::TerminalInputBytes(TerminalInputBytes {
                    session_id: sid,
                    bytes: side2_proto::WireBytes(text.into_bytes()),
                }),
                10_000,
            )?;
        }
        "report-agent" => {
            if i >= args.len() {
                return Err(Problem::invalid("report-agent requires <session_id|env>"));
            }
            let sid_arg = &args[i];
            i += 1;
            let sid_u64: u64 = if sid_arg == "env" {
                let env_id = std::env::var("SIDE2_SESSION_ID")
                    .map_err(|_| Problem::invalid("SIDE2_SESSION_ID not set"))?;
                env_id
                    .parse()
                    .map_err(|_| Problem::invalid("invalid SIDE2_SESSION_ID"))?
            } else {
                sid_arg
                    .parse()
                    .map_err(|_| Problem::invalid("invalid session_id"))?
            };
            let mut req = AgentReport {
                session_id: SessionId(sid_u64),
                state: AgentState::Unknown,
                source: String::new(),
                detail: String::new(),
                harness: String::new(),
                external_session_id: String::new(),
                seq: 0,
            };
            let mut state = String::new();
            let mut round_id = String::new();
            let mut outcome = String::new();
            let mut hook_input = false;
            while i < args.len() {
                let a = &args[i];
                i += 1;
                if a == "--external-id-from-hook" {
                    hook_input = true;
                } else if a == "--state" && i < args.len() {
                    state = args[i].clone();
                    i += 1;
                } else if a == "--source" && i < args.len() {
                    req.source = args[i].clone();
                    i += 1;
                } else if a == "--detail" && i < args.len() {
                    req.detail = args[i].clone();
                    i += 1;
                } else if a == "--harness" && i < args.len() {
                    req.harness = args[i].clone();
                    i += 1;
                } else if a == "--external-id" && i < args.len() {
                    req.external_session_id = args[i].clone();
                    i += 1;
                } else if a == "--seq" && i < args.len() {
                    req.seq = args[i].parse().map_err(|_| Problem::invalid("invalid --seq"))?;
                    i += 1;
                } else if a == "--round-id" && i < args.len() {
                    round_id = args[i].clone();
                    i += 1;
                } else if a == "--outcome" && i < args.len() {
                    outcome = args[i].clone();
                    i += 1;
                } else {
                    return Err(Problem::invalid(format!("unknown report-agent option: {a}")));
                }
            }
            if hook_input || state == "claude-notification" {
                let mut stdin_raw = String::new();
                let _ = io::stdin().read_to_string(&mut stdin_raw);
                let payload = serde_json::from_str::<Value>(&stdin_raw).ok();
                if let Some(obj) = payload.as_ref().and_then(|v| v.as_object()) {
                    // Codex replays SessionStart during automatic context compaction.
                    // No new turn began or ended. Leave both the holder and the
                    // round ledger alone, including for existing hook installations.
                    if req.harness == "codex"
                        && req.source == "hook"
                        && state == "idle"
                        && obj.get("hook_event_name").and_then(Value::as_str) == Some("SessionStart")
                        && obj.get("source").and_then(Value::as_str) == Some("compact")
                    {
                        return Ok(0);
                    }
                    if round_id.is_empty() {
                        for key in ["round_id", "turn_id", "turnId"] {
                            if let Some(s) = obj.get(key).and_then(|v| v.as_str()) {
                                if !s.is_empty() && s.len() <= 128 {
                                    round_id = s.to_string();
                                    break;
                                }
                            }
                        }
                        if !round_id.is_empty() && outcome.is_empty() && state == "idle" {
                            if let Some(v) = obj.get("outcome").and_then(|v| v.as_str()) {
                                if matches!(v, "completed" | "failed" | "cancelled") {
                                    outcome = v.to_string();
                                }
                            }
                        }
                    }
                    if req.external_session_id.is_empty() {
                        for key in ["session_id", "thread_id", "conversation_id", "conversationId"] {
                            if let Some(s) = obj.get(key).and_then(|v| v.as_str()) {
                                if !s.is_empty() {
                                    req.external_session_id = s.to_string();
                                    break;
                                }
                            }
                        }
                    }
                }
                if state == "claude-notification" {
                    let Some(obj) = payload.as_ref().and_then(|v| v.as_object()) else {
                        return Ok(0);
                    };
                    let Some(nt) = obj.get("notification_type").and_then(|v| v.as_str()) else {
                        return Ok(0);
                    };
                    if nt == "idle_prompt" {
                        state = "idle".to_string();
                    } else if nt == "permission_prompt" || nt == "elicitation_dialog" {
                        state = "blocked".to_string();
                    } else {
                        return Ok(0);
                    }
                }
            }
            req.state = parse_agent_state(&state)
                .ok_or_else(|| Problem::invalid("report-agent requires a valid --state"))?;
            if !outcome.is_empty() && round_id.is_empty() {
                return Err(Problem::invalid("--outcome requires --round-id"));
            }
            let msg = if !round_id.is_empty() {
                let has_agent_v1 = w.version >= WIRE_V5_SERVER_REVISION
                    && matches!(
                        client.call(
                            Message::ClientNegotiate(ClientNegotiate {
                                capabilities: WIRE_CAP_AGENT_V1,
                                min_frame_interval_ms: 0,
                                max_queued_bytes: 0,
                                resume_event_seq: 0,
                            }),
                            10_000,
                        )?,
                        Message::ServerCapabilities(sc) if (sc.capabilities & WIRE_CAP_AGENT_V1) != 0
                    );
                if has_agent_v1 {
                    Message::AgentTurnReport(AgentTurnReport {
                        report: req,
                        round_id,
                        outcome,
                    })
                } else if !hook_input {
                    return Err(Problem::invalid("daemon lacks agent round reporting"));
                } else {
                    Message::AgentReport(req)
                }
            } else {
                Message::AgentReport(req)
            };
            let st = match client.call(msg, 10_000)? {
                Message::AgentStatusUpdate(st) => st,
                _ => return Err(Problem::invalid("unexpected reply to report-agent")),
            };
            println!(
                "{}\tsource={}\tdetail={}",
                agent_state_name(st.state),
                st.source,
                st.detail
            );
        }
        "wait" => {
            if i >= args.len() {
                return Err(Problem::invalid("wait requires <session_id>"));
            }
            let sid = SessionId(args[i].parse().map_err(|_| Problem::invalid("invalid session_id"))?);
            i += 1;
            let mut timeout_sec = 60.0f64;
            while i < args.len() {
                let a = &args[i];
                i += 1;
                if a == "--timeout" && i < args.len() {
                    timeout_sec = args[i]
                        .parse()
                        .map_err(|_| Problem::invalid("invalid --timeout"))?;
                    i += 1;
                } else {
                    return Err(Problem::invalid(format!("unknown wait option: {a}")));
                }
            }
            let is_done = |st: AgentState| {
                matches!(st, AgentState::Idle | AgentState::Blocked | AgentState::Exited)
            };
            if let Message::AgentStatusListing(agents) =
                client.call(Message::AgentStatusList(AgentStatusList {}), 10_000)?
            {
                if let Some(hit) = agents
                    .items
                    .iter()
                    .find(|a| a.session_id == sid && is_done(a.state))
                {
                    println!(
                        "{}\tsource={}\tdetail={}",
                        agent_state_name(hit.state),
                        hit.source,
                        hit.detail
                    );
                    return Ok(0);
                }
            }
            let deadline = steady_now_ms().saturating_add((timeout_sec.max(0.0) * 1000.0) as u64);
            loop {
                let now = steady_now_ms();
                if now >= deadline {
                    eprintln!("side2ctl: wait timed out");
                    return Ok(124);
                }
                let rem = (deadline - now).min(250) as i32;
                let mut pfd = libc::pollfd {
                    fd: client.raw_fd(),
                    events: libc::POLLIN,
                    revents: 0,
                };
                let r = unsafe { libc::poll(&mut pfd, 1, rem) };
                if r > 0 && (pfd.revents & libc::POLLIN) != 0 {
                    let pkt = client.recv_packet(1000)?;
                    match pkt.message {
                        Message::AgentStatusUpdate(ag) if ag.session_id == sid && is_done(ag.state) => {
                            println!(
                                "{}\tsource={}\tdetail={}",
                                agent_state_name(ag.state),
                                ag.source,
                                ag.detail
                            );
                            return Ok(0);
                        }
                        Message::TerminalExited(ex) if ex.session_id == sid => {
                            println!("exited\tsource=process\tdetail=exit={}", ex.exit_code);
                            return Ok(0);
                        }
                        _ => {}
                    }
                }
            }
        }
        "interrupt" => {
            if i >= args.len() {
                return Err(Problem::invalid("interrupt requires <session_id>"));
            }
            let sid = SessionId(args[i].parse().map_err(|_| Problem::invalid("invalid session_id"))?);
            let _ = client.call(
                Message::TerminalInputBytes(TerminalInputBytes {
                    session_id: sid,
                    bytes: side2_proto::WireBytes(vec![0x03]),
                }),
                10_000,
            )?;
        }
        "register-session" => {
            if i >= args.len() {
                return Err(Problem::invalid("register-session requires <session_id>"));
            }
            let sid = SessionId(args[i].parse().map_err(|_| Problem::invalid("invalid session_id"))?);
            i += 1;
            let mut harness = String::new();
            let mut external_id = String::new();
            let mut cwd = String::new();
            while i < args.len() {
                let a = &args[i];
                i += 1;
                if a == "--harness" && i < args.len() {
                    harness = args[i].clone();
                    i += 1;
                } else if a == "--external-id" && i < args.len() {
                    external_id = args[i].clone();
                    i += 1;
                } else if a == "--cwd" && i < args.len() {
                    cwd = args[i].clone();
                    i += 1;
                } else {
                    return Err(Problem::invalid(format!("unknown option: {a}")));
                }
            }
            if harness.is_empty() || external_id.is_empty() {
                return Err(Problem::invalid(
                    "register-session requires --harness and --external-id",
                ));
            }
            let _ = client.call(
                Message::TerminalSessionRegister(TerminalSessionRegister {
                    session_id: sid,
                    harness,
                    external_session_id: external_id,
                    cwd,
                }),
                10_000,
            )?;
        }
        "fleet" => {
            let mut sub = "list".to_string();
            let mut json_out = false;
            if i < args.len() {
                if args[i] == "--json" {
                    json_out = true;
                    i += 1;
                } else {
                    sub = args[i].clone();
                    i += 1;
                }
            }
            match sub.as_str() {
                "list" | "ls" => {
                    while i < args.len() {
                        if args[i] == "--json" {
                            json_out = true;
                            i += 1;
                        } else {
                            return Err(Problem::invalid(format!("unknown fleet option: {}", args[i])));
                        }
                    }
                    let listing = match client.call(Message::FleetPeersList(FleetPeersList {}), 10_000)? {
                        Message::FleetPeersListing(l) => l,
                        _ => return Err(Problem::invalid("unexpected reply")),
                    };
                    if json_out {
                        let arr: Vec<Value> = listing
                            .peers
                            .iter()
                            .map(|p| {
                                json!({
                                    "id": p.id,
                                    "label": p.label,
                                    "state": fleet_state_name(p.state),
                                    "transport": p.transport,
                                    "rtt_ms": p.rtt_ms,
                                    "spaces": p.workspace.spaces.len(),
                                    "terminals": p.terminals.len(),
                                    "active_target": p.active_target,
                                    "ssh": p.ssh,
                                    "error": p.error,
                                    "protocol_version": p.protocol_version,
                                    "capabilities": p.capabilities,
                                })
                            })
                            .collect();
                        println!("{}", serde_json::to_string_pretty(&arr).unwrap_or_default());
                    } else if listing.peers.is_empty() {
                        println!("no fleet peers");
                    } else {
                        let mut rows: Vec<[String; 8]> = vec![[
                            "ID".into(),
                            "STATE".into(),
                            "TRANSPORT".into(),
                            "RTT".into(),
                            "SPACES".into(),
                            "TERMINALS".into(),
                            "TARGET".into(),
                            "ERROR".into(),
                        ]];
                        for p in &listing.peers {
                            rows.push([
                                p.id.clone(),
                                fleet_state_name(p.state).into(),
                                if p.transport.is_empty() { "-".into() } else { p.transport.clone() },
                                if p.rtt_ms > 0 { format!("{}ms", p.rtt_ms) } else { "-".into() },
                                p.workspace.spaces.len().to_string(),
                                p.terminals.len().to_string(),
                                if p.active_target.is_empty() { "-".into() } else { p.active_target.clone() },
                                p.error.clone(),
                            ]);
                        }
                        let mut widths = [0usize; 7];
                        for r in &rows {
                            for c in 0..7 {
                                widths[c] = widths[c].max(r[c].len());
                            }
                        }
                        for r in &rows {
                            for c in 0..6 {
                                print!("{:<w$}  ", r[c], w = widths[c]);
                            }
                            if r[7].is_empty() {
                                println!("{}", r[6]);
                            } else {
                                println!("{:<w$}  {}", r[6], r[7], w = widths[6]);
                            }
                        }
                    }
                }
                "reconnect" => {
                    if i >= args.len() {
                        return Err(Problem::invalid("fleet reconnect requires <id>"));
                    }
                    let peer_id = args[i].clone();
                    i += 1;
                    if i < args.len() {
                        return Err(Problem::invalid(format!("unknown fleet option: {}", args[i])));
                    }
                    let _ = client.call(
                        Message::FleetPeerReconnect(FleetPeerReconnect {
                            id: peer_id.clone(),
                        }),
                        10_000,
                    )?;
                    println!("reconnecting {peer_id}");
                }
                _ => return Err(Problem::invalid(usage_text())),
            }
        }
        _ => return Err(Problem::invalid(usage_text())),
    }

    Ok(0)
}
