//! Linux `/proc` foreground agent process discovery matching `daemon/agent_status.cpp`.

mod agy;
pub use agy::{AgyLog, AgyStream};

use std::fs;
use std::os::fd::RawFd;
use std::path::Path;
use std::sync::OnceLock;

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ForegroundAgent {
    pub harness: String,
    pub external_session_id: String,
    pub cwd: String,
    pub pid: libc::pid_t,
    pub ambiguous: bool,
    pub start_time_ms: u64,
}

pub(crate) fn conversation_uuid(id: &str) -> bool {
    id.len() == 36
        && id.bytes().enumerate().all(|(i, b)| {
            if matches!(i, 8 | 13 | 18 | 23) {
                b == b'-'
            } else {
                b.is_ascii_hexdigit()
            }
        })
}

fn boot_time_sec() -> u64 {
    static BTIME: OnceLock<u64> = OnceLock::new();
    *BTIME.get_or_init(|| {
        if let Ok(raw) = fs::read_to_string("/proc/stat") {
            for line in raw.lines() {
                if let Some(rest) = line.strip_prefix("btime ") {
                    if let Ok(v) = rest.trim().parse::<u64>() {
                        return v;
                    }
                }
            }
        }
        0
    })
}

struct TtyProc {
    stopped: bool,
    parent: libc::pid_t,
    group: libc::pid_t,
    session: libc::pid_t,
    tty: i32,
    foreground: libc::pid_t,
}

fn read_tty_proc(pid: libc::pid_t) -> Option<TtyProc> {
    let raw = fs::read_to_string(format!("/proc/{pid}/stat")).ok()?;
    let end = raw.rfind(')')?;
    let mut fields = raw[end + 1..].split_whitespace();
    let stopped = fields.next()? == "T";
    let parent = fields.next()?.parse().ok()?;
    let group = fields.next()?.parse().ok()?;
    let session = fields.next()?.parse().ok()?;
    let tty = fields.next()?.parse().ok()?;
    let foreground = fields.next()?.parse().ok()?;
    Some(TtyProc {
        stopped,
        parent,
        group,
        session,
        tty,
        foreground,
    })
}

pub(crate) fn process_start_ticks(pid: libc::pid_t) -> Option<u64> {
    let raw = fs::read_to_string(format!("/proc/{pid}/stat")).ok()?;
    raw[raw.rfind(')')? + 1..]
        .split_whitespace()
        .nth(19)?
        .parse()
        .ok()
}

pub(crate) fn process_start_time_ms(pid: libc::pid_t) -> u64 {
    let btime = boot_time_sec();
    let clk = unsafe { libc::sysconf(libc::_SC_CLK_TCK) };
    if btime == 0 || clk <= 0 {
        return 0;
    }
    let Some(ticks) = process_start_ticks(pid) else {
        return 0;
    };
    btime
        .saturating_mul(1000)
        .saturating_add(ticks.saturating_mul(1000) / (clk as u64))
}

fn process_cwd(pid: libc::pid_t) -> String {
    fs::read_link(format!("/proc/{pid}/cwd"))
        .map(|p| p.to_string_lossy().into_owned())
        .unwrap_or_default()
}

fn valid_session_id(id: &str) -> bool {
    !id.is_empty()
        && id.len() <= 256
        && !id.starts_with('-')
        && id != "."
        && id != ".."
        && id
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b'-'))
}

pub fn session_id_from_fd_path(harness: &str, mut target_path: &str) -> String {
    if let Some(s) = target_path.strip_suffix(" (deleted)") {
        target_path = s;
    }
    if !target_path.starts_with('/') {
        return String::new();
    }
    let take_single = |s: &str| -> String {
        if !s.contains('/') && valid_session_id(s) {
            s.to_string()
        } else {
            String::new()
        }
    };
    match harness {
        "agy" => {
            if let Some(p) = target_path.find("/.gemini/antigravity-cli/presence/") {
                let rest = &target_path[p + "/.gemini/antigravity-cli/presence/".len()..];
                if let Some(stem) = rest.strip_suffix(".lock") {
                    return take_single(stem);
                }
            }
            if let Some(p) = target_path.find("/.gemini/antigravity-cli/brain/") {
                let rest = &target_path[p + "/.gemini/antigravity-cli/brain/".len()..];
                if let Some((cid, tail)) = rest.split_once('/') {
                    if tail == ".system_generated/logs/transcript.jsonl"
                        || tail == ".system_generated/logs/transcript_full.jsonl"
                    {
                        return take_single(cid);
                    }
                }
            }
            String::new()
        }
        "codex" => {
            if let Some(p) = target_path.find("/.codex/thread-writer-locks/") {
                let rest = &target_path[p + "/.codex/thread-writer-locks/".len()..];
                if let Some(stem) = rest.strip_suffix(".lock") {
                    return take_single(stem);
                }
            }
            if target_path.contains("/.codex/sessions/") {
                if let Some(file) = target_path.rsplit('/').next() {
                    let stamp_end = "rollout-YYYY-MM-DDTHH-MM-SS".len();
                    if let Some(stem) = file.strip_suffix(".jsonl") {
                        if stem.starts_with("rollout-")
                            && stem.len() > stamp_end + 1
                            && stem.as_bytes()[stamp_end] == b'-'
                        {
                            return take_single(&stem[stamp_end + 1..]);
                        }
                    }
                }
            }
            String::new()
        }
        "claude" => {
            if let Some(p) = target_path.find("/.claude/projects/") {
                let rest = &target_path[p + "/.claude/projects/".len()..];
                if let Some((_, file)) = rest.split_once('/') {
                    if let Some(stem) = file.strip_suffix(".jsonl") {
                        return take_single(stem);
                    }
                }
            }
            String::new()
        }
        _ => String::new(),
    }
}

impl ForegroundAgent {
    /// Confirmed exit of this foreground agent (PID gone or reused with a
    /// different start time). Inaccessible `/proc` data returns `false`.
    pub fn has_exited(&self) -> bool {
        if self.pid <= 0 || self.start_time_ms == 0 {
            return false;
        }
        let start = process_start_time_ms(self.pid);
        if start != 0 {
            return start != self.start_time_ms;
        }
        fs::metadata(format!("/proc/{}", self.pid))
            .is_err_and(|e| e.kind() == std::io::ErrorKind::NotFound)
    }

    /// Called when a different foreground job is visible. Keep a live
    /// parent while a tool borrows the TTY. A stopped job, or control
    /// returning to the session leader, gives the terminal back to the shell.
    /// Treat inaccessible /proc data as inconclusive.
    pub fn released_terminal(&self) -> bool {
        if self.pid <= 0 || self.start_time_ms == 0 {
            return false;
        }
        if self.has_exited() {
            return true;
        }
        read_tty_proc(self.pid).is_some_and(|p| {
            p.foreground > 0 && p.group != p.foreground && (p.stopped || p.foreground == p.session)
        })
    }

    fn observe_id(&mut self, id: &str) {
        if self.ambiguous || id.is_empty() {
            return;
        }
        if self.external_session_id.is_empty() {
            self.external_session_id.push_str(id);
        } else if self.external_session_id != id {
            self.external_session_id.clear();
            self.ambiguous = true;
        }
    }

    fn inspect_fds(&mut self) {
        let Ok(rd) = fs::read_dir(format!("/proc/{}/fd", self.pid)) else {
            return;
        };
        for (seen, ent) in rd.flatten().enumerate() {
            if seen >= 256 {
                self.external_session_id.clear();
                self.ambiguous = true;
                break;
            }
            if let Ok(target) = fs::read_link(ent.path()) {
                let path = target.to_string_lossy();
                if !path.ends_with(" (deleted)") {
                    self.observe_id(&session_id_from_fd_path(&self.harness, &path));
                }
            }
        }
    }
}

// The npm launcher is a symlink to a scoped package's Node entry point.
// Resolve only plausible launchers, never arbitrary process arguments. This
// is identification for display, not authorization for direct_agent().
fn nanocoder_process(pid: libc::pid_t, args: &[&str]) -> bool {
    let name = |s: &str, file: &str| s.rsplit('/').next() == Some(file);
    if name(args[0], "nanocoder") {
        return fs::read_link(format!("/proc/{pid}/exe")).is_ok_and(|p| p.ends_with("nanocoder"));
    }
    // Only skip the optional observer's single Node flag. Still verify
    // both the runtime executable and the actual npm entry point below.
    let observer = args.get(1).is_some_and(|flag| {
        flag.starts_with("--import=/") && flag.ends_with("/nanocoder-chat.mjs")
    });
    let Some(script) = args.get(if observer { 2 } else { 1 }) else {
        return false;
    };
    if !["node", "nodejs", "bun"].iter().any(|n| name(args[0], n))
        || !(name(script, "nanocoder")
            || (name(script, "cli.js") && !script.contains("/@anthropic-ai/claude-code/")))
    {
        return false;
    }
    let Ok(exe) = fs::read_link(format!("/proc/{pid}/exe")) else {
        return false;
    };
    if !["node", "nodejs", "bun"].iter().any(|n| exe.ends_with(n)) {
        return false;
    }
    let script = Path::new(&format!("/proc/{pid}/cwd")).join(script);
    fs::canonicalize(script).is_ok_and(|p| p.ends_with("@nanocollective/nanocoder/dist/cli.js"))
}

fn command_identity(pid: libc::pid_t) -> Option<ForegroundAgent> {
    let raw = fs::read(format!("/proc/{pid}/cmdline")).ok()?;
    let args: Vec<&str> = raw
        .split(|&b| b == 0)
        .filter(|s| !s.is_empty())
        .filter_map(|s| std::str::from_utf8(s).ok())
        .collect();
    if args.is_empty() {
        return None;
    }
    fn basename(p: &str) -> &str {
        p.rsplit('/').next().unwrap_or(p)
    }
    if nanocoder_process(pid, &args) {
        // Do not infer recovery identity from the hook key or a --resume
        // argument. The active saved conversation can change within this PTY.
        return Some(ForegroundAgent {
            harness: "nanocoder".into(),
            cwd: process_cwd(pid),
            pid,
            start_time_ms: process_start_time_ms(pid),
            ..Default::default()
        });
    }
    let mut name = basename(args[0]);
    let mut cmd_idx = 0usize;
    if matches!(name, "node" | "nodejs" | "bun") && args.len() > 1 {
        cmd_idx = 1;
        name = basename(args[1]);
        if name == "cli.js" && args[1].contains("/@anthropic-ai/claude-code/") {
            name = "claude";
        }
        if let Some(stripped) = name.strip_suffix(".js") {
            name = stripped;
        }
    }
    let known = |h: &str| matches!(h, "claude" | "codex" | "agy");
    let owned_name: String;
    let harness = if known(name) {
        name
    } else {
        let exe = fs::read_link(format!("/proc/{pid}/exe")).ok()?;
        let dir = exe.parent();
        let is_claude_ver = dir
            .and_then(|d| d.file_name())
            .is_some_and(|n| n == "versions")
            && dir
                .and_then(|d| d.parent())
                .and_then(|d| d.file_name())
                .is_some_and(|n| n == "claude");
        owned_name = if is_claude_ver {
            "claude".into()
        } else {
            exe.file_name()?.to_string_lossy().into_owned()
        };
        if !known(&owned_name) {
            return None;
        }
        cmd_idx = 0;
        owned_name.as_str()
    };

    if harness == "codex" && args.get(cmd_idx + 1) == Some(&"app-server") {
        return None;
    }
    let mut found = ForegroundAgent {
        ambiguous: false,
        harness: harness.to_string(),
        external_session_id: String::new(),
        cwd: process_cwd(pid),
        pid,
        start_time_ms: process_start_time_ms(pid),
    };
    let mut i = cmd_idx + 1;
    while i < args.len() {
        let arg = args[i];
        if arg == "--" {
            break;
        }
        let id = if arg == "--resume"
            || arg == "--conversation"
            || (harness == "codex" && arg == "resume")
        {
            args.get(i + 1).copied().unwrap_or("")
        } else if let Some(rest) = arg
            .strip_prefix("--conversation=")
            .or_else(|| arg.strip_prefix("--resume="))
        {
            rest
        } else {
            ""
        };
        if valid_session_id(id) {
            found.observe_id(id);
        }
        i += 1;
    }
    found.inspect_fds();
    Some(found)
}

/// Probe the foreground process of a local PTY master fd (and root child pid).
pub fn probe_foreground_agent(master_fd: Option<RawFd>, root_pid: libc::pid_t) -> ForegroundAgent {
    let mut candidate_pids = Vec::new();
    if let Some(mfd) = master_fd {
        let fg = unsafe { libc::tcgetpgrp(mfd) };
        if fg > 0 {
            candidate_pids.push(fg);
        }
    }
    if root_pid > 0 {
        if let Some(tp) = read_tty_proc(root_pid) {
            if tp.tty != 0 {
                if tp.foreground > 0 && !candidate_pids.contains(&tp.foreground) {
                    candidate_pids.push(tp.foreground);
                }
                if tp.group == tp.foreground && tp.group > 0 && !candidate_pids.contains(&tp.group)
                {
                    candidate_pids.push(tp.group);
                }
                // Scan children of root_pid in the same tty/session if foreground group leader isn't the agent
                if let Ok(children) = fs::read_to_string(format!("/proc/{root_pid}/task/{root_pid}/children")) {
                    for tok in children.split_whitespace() {
                        if let Ok(cpid) = tok.parse::<libc::pid_t>() {
                            if let Some(ctp) = read_tty_proc(cpid) {
                                if ctp.tty == tp.tty
                                    && ctp.session == tp.session
                                    && ctp.group == tp.foreground
                                    && !candidate_pids.contains(&cpid)
                                {
                                    candidate_pids.push(cpid);
                                }
                            }
                        }
                    }
                }
                if tp.group == tp.foreground && !candidate_pids.contains(&root_pid) {
                    candidate_pids.push(root_pid);
                }
            }
        }
    }

    for pid in &candidate_pids {
        if let Some(found) = command_identity(*pid) {
            return found;
        }
    }
    // Even if no known harness matched, still report the foreground process cwd if available.
    for pid in &candidate_pids {
        let cwd = process_cwd(*pid);
        if !cwd.is_empty() && Path::new(&cwd).is_dir() {
            return ForegroundAgent {
                cwd,
                pid: *pid,
                ..Default::default()
            };
        }
    }
    ForegroundAgent::default()
}

pub fn native_agent_path(path: &Path, harness: &str) -> bool {
    if harness.is_empty() {
        return false;
    }
    let name = path.file_name().and_then(|n| n.to_str()).unwrap_or("");
    if name == harness {
        return true;
    }
    if harness == "claude" {
        if let Some(dir) = path.parent() {
            let is_ver = dir.file_name().and_then(|n| n.to_str()) == Some("versions")
                && dir
                    .parent()
                    .and_then(|d| d.file_name())
                    .and_then(|n| n.to_str())
                    == Some("claude");
            if is_ver
                && !name.is_empty()
                && name.bytes().all(|b| b.is_ascii_digit() || b == b'.')
            {
                return true;
            }
        }
    }
    false
}

fn is_exec_shell_cmdline(raw: &[u8]) -> bool {
    let mut parts = raw.split(|&b| b == 0).filter(|s| !s.is_empty());
    let Some(_exe) = parts.next() else {
        return false;
    };
    let Some(subcmd) = parts.next() else {
        return false;
    };
    let Some(sep) = parts.next() else {
        return false;
    };
    let Some(_inner) = parts.next() else {
        return false;
    };
    subcmd == b"exec-shell" && sep == b"--"
}

fn is_side2_exec_shell(pid: libc::pid_t) -> bool {
    let Ok(exe) = fs::read_link(format!("/proc/{pid}/exe")) else {
        return false;
    };
    let exe_name = exe.file_name().and_then(|n| n.to_str()).unwrap_or("");
    if exe_name != "side2d" {
        return false;
    }
    let Ok(cmdline) = fs::read(format!("/proc/{pid}/cmdline")) else {
        return false;
    };
    is_exec_shell_cmdline(&cmdline)
}

/// Resolve the exact foreground PID eligible for guarded `agent.message` submission.
///
/// Accepts either:
/// 1. A direct native agent (`root` is the session leader, foreground pgrp, and verified agent exe), or
/// 2. When `allow_exec_shell` is true, a verified native agent forked directly by SIDE2's own
///    `side2d exec-shell -- <agent>` wrapper (still strictly refusing plain shells: once the agent
///    exits, `exec-shell` `exec`s `$SHELL` in-place, immediately invalidating `is_side2_exec_shell`).
pub fn direct_agent_pid(
    root: libc::pid_t,
    harness: &str,
    allow_exec_shell: bool,
) -> Option<libc::pid_t> {
    if root <= 0 || harness.is_empty() {
        return None;
    }
    let tty = read_tty_proc(root)?;
    if tty.session != root || tty.tty == 0 {
        return None;
    }
    if tty.foreground == root {
        let actual = fs::read_link(format!("/proc/{root}/exe")).ok()?;
        return native_agent_path(&actual, harness).then_some(root);
    }
    if !allow_exec_shell || !is_side2_exec_shell(root) {
        return None;
    }
    let fg = tty.foreground;
    if fg <= 0 || fg == root {
        return None;
    }
    let fg_tty = read_tty_proc(fg)?;
    if fg_tty.stopped
        || fg_tty.parent != root
        || fg_tty.session != root
        || fg_tty.tty != tty.tty
        || fg_tty.group != fg
        || fg_tty.foreground != fg
    {
        return None;
    }
    let actual = fs::read_link(format!("/proc/{fg}/exe")).ok()?;
    native_agent_path(&actual, harness).then_some(fg)
}

pub fn direct_agent(root: libc::pid_t, harness: &str) -> bool {
    direct_agent_pid(root, harness, false).is_some()
}

pub fn holder_pty_child(holder_fd: RawFd) -> libc::pid_t {
    if holder_fd < 0 {
        return -1;
    }
    let mut cred: libc::ucred = unsafe { std::mem::zeroed() };
    let mut len = std::mem::size_of::<libc::ucred>() as libc::socklen_t;
    if unsafe {
        libc::getsockopt(
            holder_fd,
            libc::SOL_SOCKET,
            libc::SO_PEERCRED,
            (&mut cred as *mut libc::ucred).cast::<libc::c_void>(),
            &mut len,
        )
    } != 0
        || cred.pid <= 0
    {
        return -1;
    }
    let Ok(raw) = fs::read_to_string(format!("/proc/{}/task/{}/children", cred.pid, cred.pid)) else {
        return -1;
    };
    for tok in raw.split_whitespace() {
        if let Ok(cpid) = tok.parse::<libc::pid_t>() {
            if cpid > 0 {
                return cpid;
            }
        }
    }
    -1
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn foreground_liveness_requires_positive_evidence() {
        let pid = std::process::id() as i32;
        let mut agent = ForegroundAgent {
            pid,
            start_time_ms: process_start_time_ms(pid),
            ..Default::default()
        };
        assert!(!agent.has_exited());
        assert!(!agent.released_terminal());
        agent.start_time_ms += 1;
        assert!(agent.has_exited());
        assert!(agent.released_terminal());
        agent.start_time_ms = 0;
        assert!(!agent.has_exited());
        assert!(!agent.released_terminal());
    }

    #[test]
    fn exec_shell_cmdline_parser_rejects_plain_shells() {
        assert!(is_exec_shell_cmdline(
            b"/home/u/.local/bin/side2d\0exec-shell\0--\0agy\0--resume\0abc\0"
        ));
        assert!(!is_exec_shell_cmdline(b"/bin/bash\0-l\0"));
        assert!(!is_exec_shell_cmdline(b"/home/u/.local/bin/side2d\0exec-shell\0--\0"));
        assert!(!is_exec_shell_cmdline(b"/home/u/.local/bin/side2d\0daemon\0"));
    }
}
