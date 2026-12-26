//! Supervised external updater (`tools/updater.{hpp,cpp}`):
//! `side2d updater <apply|resume|status>` with exclusive flock, staged SHA-256
//! verification, inert `--self-check`, atomic `current` symlink switch,
//! deadline-bounded daemon + live-holder attach probe, automatic rollback,
//! durable quarantine in `update_trust.json`, and bounded `resume` recovery.

use std::collections::BTreeSet;
use std::ffi::CString;
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::thread;
use std::time::Duration;

use serde_json::{json, Value};
use side2_core::{
    default_socket, default_state, hash_file_streaming, ReleaseTrustStore,
    MAX_RELEASE_BINARY_BYTES,
};
use side2_crypto::{hex_encode, random_bytes};
use side2_net::unix_io::{peer_cred, peer_is_euid, unix_sockaddr};
use side2_proto::{
    decode, encode, payload_size, ErrorResponse, Hello, Message, Packet, Ping, RequestId,
    SessionId, TerminalAttach, TerminalList, WorkspaceGet, PROTOCOL_VERSION,
};
use side2_vt::{steady_now_ms, wall_now_ms};

static TMP_COUNTER: AtomicU64 = AtomicU64::new(1);

fn default_release_root() -> PathBuf {
    if let Ok(v) = std::env::var("SIDE2_RELEASE_ROOT") {
        if !v.is_empty() {
            return PathBuf::from(v);
        }
    }
    let data_home = std::env::var("XDG_DATA_HOME")
        .ok()
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| {
            let h = std::env::var("HOME").unwrap_or_else(|_| ".".into());
            format!("{h}/.local/share")
        });
    PathBuf::from(data_home).join("side2")
}

fn normalize_sha256(raw: &str) -> Option<String> {
    if raw.len() != 64 || !raw.bytes().all(|b| b.is_ascii_hexdigit()) {
        return None;
    }
    Some(raw.to_ascii_lowercase())
}

fn valid_release_id(id: &str) -> bool {
    !id.is_empty()
        && id.len() <= 128
        && id != "."
        && id != ".."
        && id
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'.' || b == b'_' || b == b'-')
}

fn safe_release_target(target: &str) -> bool {
    if target.is_empty() || target.contains('\0') {
        return false;
    }
    for comp in Path::new(target).components() {
        if matches!(comp, std::path::Component::ParentDir) {
            return false;
        }
    }
    true
}

fn resolve_release_dir(root: &Path, target: &str) -> PathBuf {
    let p = Path::new(target);
    if p.is_absolute() {
        p.to_path_buf()
    } else {
        root.join(p)
    }
}

fn cstr(p: &Path) -> Result<CString, String> {
    CString::new(p.as_os_str().as_bytes()).map_err(|_| "path contains NUL".to_string())
}

fn fsync_dir(dir: &Path) -> Result<(), String> {
    let cp = cstr(dir)?;
    let fd = unsafe { libc::open(cp.as_ptr(), libc::O_RDONLY | libc::O_DIRECTORY | libc::O_CLOEXEC) };
    if fd < 0 {
        return Err(format!(
            "open dir for fsync failed ({}): {}",
            dir.display(),
            io::Error::last_os_error()
        ));
    }
    let rc = unsafe { libc::fsync(fd) };
    let err = io::Error::last_os_error();
    unsafe { libc::close(fd) };
    if rc != 0 {
        let code = err.raw_os_error().unwrap_or(0);
        if code != libc::EINVAL && code != libc::EROFS && code != libc::EBADF {
            return Err(format!("fsync dir failed ({}): {err}", dir.display()));
        }
    }
    Ok(())
}

fn atomic_write_file(path: &Path, content: &[u8], mode: u32) -> Result<(), String> {
    let parent = path
        .parent()
        .filter(|p| !p.as_os_str().is_empty())
        .unwrap_or_else(|| Path::new("."));
    fs::create_dir_all(parent)
        .map_err(|e| format!("create_directories failed ({}): {e}", parent.display()))?;
    let seq = TMP_COUNTER.fetch_add(1, Ordering::Relaxed);
    let fname = path
        .file_name()
        .map(|n| n.to_string_lossy().into_owned())
        .unwrap_or_else(|| "file".into());
    let tmp = parent.join(format!(".{fname}.tmp.{}.{seq}", std::process::id()));
    let ctmp = cstr(&tmp)?;
    let cpath = cstr(path)?;

    let fd = unsafe {
        libc::open(
            ctmp.as_ptr(),
            libc::O_CREAT | libc::O_EXCL | libc::O_WRONLY | libc::O_CLOEXEC | libc::O_NOFOLLOW,
            mode as libc::mode_t,
        )
    };
    if fd < 0 {
        return Err(format!(
            "open temp file failed ({}): {}",
            tmp.display(),
            io::Error::last_os_error()
        ));
    }
    let owned = unsafe { OwnedFd::from_raw_fd(fd) };
    let mut off = 0;
    while off < content.len() {
        let n = unsafe {
            libc::write(
                owned.as_raw_fd(),
                content[off..].as_ptr().cast::<libc::c_void>(),
                content.len() - off,
            )
        };
        if n < 0 {
            let err = io::Error::last_os_error();
            if err.raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            drop(owned);
            let _ = unsafe { libc::unlink(ctmp.as_ptr()) };
            return Err(format!("write failed: {err}"));
        }
        off += n as usize;
    }
    unsafe {
        libc::fchmod(owned.as_raw_fd(), mode as libc::mode_t);
        libc::fsync(owned.as_raw_fd());
    }
    drop(owned);
    if unsafe { libc::rename(ctmp.as_ptr(), cpath.as_ptr()) } != 0 {
        let err = io::Error::last_os_error();
        let _ = unsafe { libc::unlink(ctmp.as_ptr()) };
        return Err(format!("rename failed ({}): {err}", path.display()));
    }
    let _ = fsync_dir(parent);
    Ok(())
}

fn atomic_replace_symlink(link_path: &Path, target: &str) -> Result<(), String> {
    let parent = link_path
        .parent()
        .filter(|p| !p.as_os_str().is_empty())
        .unwrap_or_else(|| Path::new("."));
    fs::create_dir_all(parent)
        .map_err(|e| format!("create_directories failed ({}): {e}", parent.display()))?;
    let seq = TMP_COUNTER.fetch_add(1, Ordering::Relaxed);
    let fname = link_path
        .file_name()
        .map(|n| n.to_string_lossy().into_owned())
        .unwrap_or_else(|| "current".into());
    let tmp = parent.join(format!(".{fname}.sym.{}.{seq}", std::process::id()));
    let ctmp = cstr(&tmp)?;
    let ctarget = CString::new(target).map_err(|_| "symlink target contains NUL".to_string())?;
    let clink = cstr(link_path)?;
    if unsafe { libc::symlink(ctarget.as_ptr(), ctmp.as_ptr()) } != 0 {
        return Err(format!("symlink failed: {}", io::Error::last_os_error()));
    }
    if unsafe { libc::rename(ctmp.as_ptr(), clink.as_ptr()) } != 0 {
        let err = io::Error::last_os_error();
        let _ = unsafe { libc::unlink(ctmp.as_ptr()) };
        return Err(format!("rename symlink failed: {err}"));
    }
    let _ = fsync_dir(parent);
    Ok(())
}

struct UpdaterLock {
    fd: OwnedFd,
}

impl UpdaterLock {
    fn try_acquire(lock_path: &Path) -> Result<Option<Self>, String> {
        if let Some(p) = lock_path.parent() {
            fs::create_dir_all(p).map_err(|e| format!("mkdir lock dir: {e}"))?;
        }
        let cp = cstr(lock_path)?;
        let fd = unsafe {
            libc::open(
                cp.as_ptr(),
                libc::O_CREAT | libc::O_RDWR | libc::O_CLOEXEC,
                0o600 as libc::mode_t,
            )
        };
        if fd < 0 {
            return Err(format!("open updater.lock: {}", io::Error::last_os_error()));
        }
        let owned = unsafe { OwnedFd::from_raw_fd(fd) };
        if unsafe { libc::flock(owned.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } != 0 {
            let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
            if err == libc::EWOULDBLOCK || err == libc::EAGAIN {
                return Ok(None);
            }
            return Err(format!("flock updater.lock failed: {err}"));
        }
        Ok(Some(Self { fd: owned }))
    }
}

impl Drop for UpdaterLock {
    fn drop(&mut self) {
        unsafe {
            libc::flock(self.fd.as_raw_fd(), libc::LOCK_UN);
        }
    }
}

#[derive(Debug, Clone)]
struct PendingTx {
    tx_id: String,
    state: String,
    candidate_release: String,
    candidate_sha256: String,
    last_good_release: String,
    expected_session_ids: Vec<u64>,
    prev_daemon_id: u64,
    started_at_ms: u64,
    updated_at_ms: u64,
    attempts: u32,
    last_error: String,
}

impl PendingTx {
    fn to_json(&self) -> Value {
        json!({
            "tx_id": self.tx_id,
            "state": self.state,
            "candidate_release": self.candidate_release,
            "candidate_sha256": self.candidate_sha256,
            "last_good_release": self.last_good_release,
            "expected_session_ids": self.expected_session_ids,
            "prev_daemon_id": self.prev_daemon_id,
            "started_at_ms": self.started_at_ms,
            "updated_at_ms": self.updated_at_ms,
            "attempts": self.attempts,
            "last_error": self.last_error,
        })
    }

    fn from_json(v: &Value) -> Result<Self, String> {
        if !v.is_object() {
            return Err("pending_tx.json is not an object".into());
        }
        let s = |k: &str| v.get(k).and_then(|x| x.as_str()).unwrap_or("").to_string();
        let u = |k: &str| v.get(k).and_then(|x| x.as_u64()).unwrap_or(0);
        let expected_session_ids = v
            .get("expected_session_ids")
            .and_then(|x| x.as_array())
            .map(|a| a.iter().filter_map(|el| el.as_u64()).collect())
            .unwrap_or_default();
        Ok(Self {
            tx_id: s("tx_id"),
            state: s("state"),
            candidate_release: s("candidate_release"),
            candidate_sha256: s("candidate_sha256"),
            last_good_release: s("last_good_release"),
            expected_session_ids,
            prev_daemon_id: u("prev_daemon_id"),
            started_at_ms: u("started_at_ms"),
            updated_at_ms: u("updated_at_ms"),
            attempts: u("attempts") as u32,
            last_error: s("last_error"),
        })
    }

    fn is_terminal(&self) -> bool {
        matches!(
            self.state.as_str(),
            "committed" | "rolled_back" | "aborted" | "halted_manual_repair"
        )
    }

    fn save(&mut self, release_root: &Path) -> Result<(), String> {
        self.updated_at_ms = wall_now_ms();
        let out = format!(
            "{}\n",
            serde_json::to_string_pretty(&self.to_json()).unwrap_or_default()
        );
        atomic_write_file(&release_root.join("pending_tx.json"), out.as_bytes(), 0o600)
    }

    fn load(release_root: &Path) -> Result<Option<Self>, String> {
        let p = release_root.join("pending_tx.json");
        if !p.exists() {
            return Ok(None);
        }
        let raw = fs::read_to_string(&p).map_err(|e| format!("read pending_tx.json: {e}"))?;
        let v: Value =
            serde_json::from_str(&raw).map_err(|e| format!("parse pending_tx.json: {e}"))?;
        Ok(Some(Self::from_json(&v)?))
    }
}

/// `update_trust.json` is read and written only through the daemon's own
/// store, which locks it and refuses a file it cannot parse. An unreadable
/// file is an error here, never "not quarantined".
fn is_quarantined(state_dir: &Path, sha256: &str) -> Result<bool, String> {
    ReleaseTrustStore::open(state_dir)
        .map(|store| store.is_quarantined(sha256))
        .map_err(|e| format!("update_trust_unreadable: {}", e.message))
}

fn quarantine_sha256(state_dir: &Path, sha256: &str, reason: &str) -> Result<(), String> {
    if sha256.is_empty() {
        return Ok(());
    }
    let mut reason = reason.to_string();
    if reason.len() > 512 {
        let mut cut = 512;
        while !reason.is_char_boundary(cut) {
            cut -= 1;
        }
        reason.truncate(cut);
    }
    ReleaseTrustStore::new(state_dir)
        .and_then(|store| store.quarantine_sha256(sha256, &reason, wall_now_ms(), 0, ""))
        .map_err(|e| e.message)
}

struct CmdResult {
    started: bool,
    timed_out: bool,
    exit_code: Option<i32>,
    term_signal: Option<i32>,
    output: String,
    error: String,
}

fn run_command_bounded(
    argv: &[String],
    extra_env: &[(&str, String)],
    timeout_ms: u64,
    isolate_pgrp: bool,
) -> CmdResult {
    let mut res = CmdResult {
        started: false,
        timed_out: false,
        exit_code: None,
        term_signal: None,
        output: String::new(),
        error: String::new(),
    };
    let mut pipefd = [0i32; 2];
    if unsafe { libc::pipe2(pipefd.as_mut_ptr(), libc::O_CLOEXEC | libc::O_NONBLOCK) } != 0 {
        res.error = format!("pipe2 failed: {}", io::Error::last_os_error());
        return res;
    }
    let c_argv: Vec<CString> = match argv.iter().map(|s| CString::new(s.as_str())).collect() {
        Ok(v) => v,
        Err(_) => {
            unsafe {
                libc::close(pipefd[0]);
                libc::close(pipefd[1]);
            }
            res.error = "argv contains NUL".into();
            return res;
        }
    };
    let c_env: Vec<(CString, CString)> = extra_env
        .iter()
        .filter_map(|(k, v)| Some((CString::new(*k).ok()?, CString::new(v.as_str()).ok()?)))
        .collect();

    let pid = unsafe { libc::fork() };
    if pid < 0 {
        unsafe {
            libc::close(pipefd[0]);
            libc::close(pipefd[1]);
        }
        res.error = format!("fork failed: {}", io::Error::last_os_error());
        return res;
    }
    if pid == 0 {
        unsafe {
            if isolate_pgrp {
                libc::setpgid(0, 0);
            }
            let devnull = libc::open(c"/dev/null".as_ptr(), libc::O_RDONLY);
            if devnull >= 0 {
                libc::dup2(devnull, libc::STDIN_FILENO);
                libc::close(devnull);
            }
            libc::dup2(pipefd[1], libc::STDOUT_FILENO);
            libc::dup2(pipefd[1], libc::STDERR_FILENO);
            libc::close(pipefd[0]);
            libc::close(pipefd[1]);
            for (k, v) in &c_env {
                libc::setenv(k.as_ptr(), v.as_ptr(), 1);
            }
            let mut ptrs: Vec<*const libc::c_char> = c_argv.iter().map(|s| s.as_ptr()).collect();
            ptrs.push(std::ptr::null());
            libc::execvp(ptrs[0], ptrs.as_ptr());
            libc::_exit(127);
        }
    }

    unsafe { libc::close(pipefd[1]) };
    let read_fd = unsafe { OwnedFd::from_raw_fd(pipefd[0]) };
    res.started = true;

    let drain = |out: &mut String| {
        const MAX_CAP: usize = 16384;
        let mut buf = [0u8; 4096];
        loop {
            let n = unsafe {
                libc::read(
                    read_fd.as_raw_fd(),
                    buf.as_mut_ptr().cast::<libc::c_void>(),
                    buf.len(),
                )
            };
            if n > 0 {
                if out.len() < MAX_CAP {
                    let take = (n as usize).min(MAX_CAP - out.len());
                    out.push_str(&String::from_utf8_lossy(&buf[..take]));
                }
                continue;
            }
            if n < 0 && io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            break;
        }
    };

    let deadline = steady_now_ms().saturating_add(timeout_ms.max(100));
    let mut status: libc::c_int = 0;
    let mut exited = false;
    loop {
        let w = unsafe { libc::waitpid(pid, &mut status, libc::WNOHANG) };
        if w == pid {
            exited = true;
            break;
        }
        if w < 0 && io::Error::last_os_error().raw_os_error() != Some(libc::EINTR) {
            res.error = format!("waitpid failed: {}", io::Error::last_os_error());
            break;
        }
        drain(&mut res.output);
        let now = steady_now_ms();
        if now >= deadline {
            res.timed_out = true;
            unsafe {
                if isolate_pgrp {
                    libc::kill(-pid, libc::SIGKILL);
                }
                libc::kill(pid, libc::SIGKILL);
                libc::waitpid(pid, &mut status, 0);
            }
            drain(&mut res.output);
            res.error = format!("command timed out after {timeout_ms}ms");
            return res;
        }
        let wait_ms = (deadline - now).clamp(1, 25) as i32;
        let mut pfd = libc::pollfd {
            fd: read_fd.as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        unsafe { libc::poll(&mut pfd, 1, wait_ms) };
    }
    drain(&mut res.output);
    if exited {
        if libc::WIFEXITED(status) {
            res.exit_code = Some(libc::WEXITSTATUS(status));
        } else if libc::WIFSIGNALED(status) {
            res.term_signal = Some(libc::WTERMSIG(status));
        }
    }
    res
}

struct TimedIpc {
    fd: OwnedFd,
    next_req: u64,
}

impl TimedIpc {
    fn connect(socket_path: &Path, deadline_ms: u64) -> Result<Self, (String, bool)> {
        let addr = unix_sockaddr(socket_path).map_err(|e| (e.message, false))?;
        let raw = unsafe {
            libc::socket(
                libc::AF_UNIX,
                libc::SOCK_STREAM | libc::SOCK_CLOEXEC | libc::SOCK_NONBLOCK,
                0,
            )
        };
        if raw < 0 {
            return Err((format!("socket failed: {}", io::Error::last_os_error()), false));
        }
        let owned = unsafe { OwnedFd::from_raw_fd(raw) };
        let rc = unsafe {
            libc::connect(
                owned.as_raw_fd(),
                (&addr as *const libc::sockaddr_un).cast::<libc::sockaddr>(),
                std::mem::size_of::<libc::sockaddr_un>() as libc::socklen_t,
            )
        };
        if rc < 0 {
            let e = io::Error::last_os_error().raw_os_error().unwrap_or(0);
            if e == libc::EINPROGRESS || e == libc::EAGAIN {
                let now = steady_now_ms();
                if now >= deadline_ms {
                    return Err(("connect timed out".into(), false));
                }
                let rem = (deadline_ms - now).min(60_000) as i32;
                let mut pfd = libc::pollfd {
                    fd: owned.as_raw_fd(),
                    events: libc::POLLOUT,
                    revents: 0,
                };
                let prc = unsafe { libc::poll(&mut pfd, 1, rem) };
                if prc <= 0 {
                    return Err((
                        if prc == 0 {
                            "connect timed out".into()
                        } else {
                            "poll connect failed".into()
                        },
                        false,
                    ));
                }
                let mut so_err: libc::c_int = 0;
                let mut len = std::mem::size_of::<libc::c_int>() as libc::socklen_t;
                let g = unsafe {
                    libc::getsockopt(
                        owned.as_raw_fd(),
                        libc::SOL_SOCKET,
                        libc::SO_ERROR,
                        (&mut so_err as *mut libc::c_int).cast::<libc::c_void>(),
                        &mut len,
                    )
                };
                if g != 0 || so_err != 0 {
                    let ref_or_miss = so_err == libc::ECONNREFUSED || so_err == libc::ENOENT;
                    return Err((format!("connect failed: errno {so_err}"), ref_or_miss));
                }
            } else {
                let ref_or_miss = e == libc::ECONNREFUSED || e == libc::ENOENT;
                return Err((format!("connect failed: errno {e}"), ref_or_miss));
            }
        }
        if !peer_is_euid(owned.as_raw_fd()) {
            return Err(("unexpected daemon uid (SO_PEERCRED mismatch)".into(), false));
        }
        Ok(Self {
            fd: owned,
            next_req: 1,
        })
    }

    fn send_pkt(&self, pkt: &Packet, deadline_ms: u64) -> Result<(), String> {
        let b = encode(pkt).map_err(|e| format!("encode failed: {}", e.message))?;
        let mut pos = 0;
        while pos < b.len() {
            let now = steady_now_ms();
            if now >= deadline_ms {
                return Err("send timed out".into());
            }
            let rem = (deadline_ms - now).min(60_000) as i32;
            let mut pfd = libc::pollfd {
                fd: self.fd.as_raw_fd(),
                events: libc::POLLOUT,
                revents: 0,
            };
            let prc = unsafe { libc::poll(&mut pfd, 1, rem) };
            if prc < 0 {
                if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                return Err("poll send failed".into());
            }
            if prc == 0 {
                return Err("send timed out".into());
            }
            let n = unsafe {
                libc::send(
                    self.fd.as_raw_fd(),
                    b[pos..].as_ptr().cast::<libc::c_void>(),
                    b.len() - pos,
                    libc::MSG_NOSIGNAL,
                )
            };
            if n < 0 {
                let e = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if e == libc::EINTR || e == libc::EAGAIN || e == libc::EWOULDBLOCK {
                    continue;
                }
                return Err(format!("send failed: errno {e}"));
            }
            if n == 0 {
                return Err("socket closed during send".into());
            }
            pos += n as usize;
        }
        Ok(())
    }

    fn recv_exact(&self, dst: &mut [u8], deadline_ms: u64) -> Result<(), String> {
        let mut pos = 0;
        while pos < dst.len() {
            let now = steady_now_ms();
            if now >= deadline_ms {
                return Err("recv timed out".into());
            }
            let rem = (deadline_ms - now).min(60_000) as i32;
            let mut pfd = libc::pollfd {
                fd: self.fd.as_raw_fd(),
                events: libc::POLLIN,
                revents: 0,
            };
            let prc = unsafe { libc::poll(&mut pfd, 1, rem) };
            if prc < 0 {
                if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                return Err("poll recv failed".into());
            }
            if prc == 0 {
                return Err("recv timed out".into());
            }
            let n = unsafe {
                libc::recv(
                    self.fd.as_raw_fd(),
                    dst[pos..].as_mut_ptr().cast::<libc::c_void>(),
                    dst.len() - pos,
                    0,
                )
            };
            if n < 0 {
                let e = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if e == libc::EINTR || e == libc::EAGAIN || e == libc::EWOULDBLOCK {
                    continue;
                }
                return Err(format!("recv failed: errno {e}"));
            }
            if n == 0 {
                return Err("eof".into());
            }
            pos += n as usize;
        }
        Ok(())
    }

    fn call(&mut self, msg: Message, deadline_ms: u64) -> Result<Message, String> {
        let rid = RequestId(self.next_req);
        self.next_req += 1;
        self.send_pkt(
            &Packet {
                request_id: rid,
                message: msg,
            },
            deadline_ms,
        )?;
        loop {
            let mut hdr = [0u8; 4];
            self.recv_exact(&mut hdr, deadline_ms)?;
            let plen = payload_size(&hdr).map_err(|e| e.message)? as usize;
            let mut frame = vec![0u8; 4 + plen];
            frame[..4].copy_from_slice(&hdr);
            self.recv_exact(&mut frame[4..], deadline_ms)?;
            let pkt = decode(&frame[4..]).map_err(|e| e.message)?;
            if pkt.request_id != rid {
                continue;
            }
            if let Message::ErrorResponse(ErrorResponse { message, .. }) = pkt.message {
                return Err(message);
            }
            return Ok(pkt.message);
        }
    }
}

fn discover_holder_sessions(state_dir: &Path) -> BTreeSet<u64> {
    let mut out = BTreeSet::new();
    let dir = state_dir.join("holders");
    let Ok(entries) = fs::read_dir(&dir) else {
        return out;
    };
    for ent in entries.flatten() {
        let name = ent.file_name();
        let Some(ns) = name.to_str() else { continue };
        if let Some(stem) = ns.strip_suffix(".sock") {
            let digits = stem.strip_prefix("session_").unwrap_or(stem);
            if let Ok(sid) = digits.parse::<u64>() {
                if sid > 0 {
                    out.insert(sid);
                }
            }
        }
    }
    out
}

fn query_running_daemon(socket_path: &Path, state_dir: &Path) -> (u64, Vec<u64>) {
    let mut expected = discover_holder_sessions(state_dir);
    let mut daemon_id = 0u64;
    let deadline = steady_now_ms().saturating_add(1500);
    if let Ok(mut ipc) = TimedIpc::connect(socket_path, deadline) {
        if let Ok(Message::Welcome(w)) = ipc.call(
            Message::Hello(Hello {
                version: PROTOCOL_VERSION,
                client_name: "side2-updater-pre".into(),
            }),
            deadline,
        ) {
            daemon_id = w.daemon_id.0;
            for t in &w.terminals {
                if t.alive && t.session_id.0 > 0 {
                    expected.insert(t.session_id.0);
                }
            }
        }
    }
    (daemon_id, expected.into_iter().collect())
}

struct ProbeOutcome {
    ok: bool,
    daemon_id: u64,
    verified_holders: usize,
    reason: String,
    /// Digest of the executable the answering daemon runs, when it could
    /// be read. Reported, not enforced: a host may start the daemon from a
    /// copy outside the release directory.
    running_sha256: String,
}

/// Digest of the executable of the process at the other end of `fd`.
fn peer_exe_sha256(fd: RawFd) -> String {
    let Some((_, pid)) = peer_cred(fd).filter(|(_, pid)| *pid > 0) else {
        return String::new();
    };
    hash_file_streaming(Path::new(&format!("/proc/{pid}/exe")), MAX_RELEASE_BINARY_BYTES)
        .map(|d| d.sha256_hex)
        .unwrap_or_default()
}

fn probe_daemon(
    socket_path: &Path,
    expected_sessions: &[u64],
    prev_daemon_id: u64,
    crash_detect_ms: u64,
    ready_timeout_ms: u64,
    stability_ms: u64,
) -> ProbeOutcome {
    let start = steady_now_ms();
    let ready_deadline = start.saturating_add(ready_timeout_ms);
    let crash_deadline = start.saturating_add(crash_detect_ms);
    let mut last_err = "daemon did not become ready".to_string();
    let mut ever_connected = false;

    loop {
        let now = steady_now_ms();
        if now >= ready_deadline {
            return ProbeOutcome {
                ok: false,
                daemon_id: 0,
                verified_holders: 0,
                reason: format!("ready_timeout: {last_err}"),
                running_sha256: String::new(),
            };
        }
        let attempt_deadline = ready_deadline.min(now.saturating_add(2500));
        let mut ipc = match TimedIpc::connect(socket_path, attempt_deadline) {
            Ok(c) => {
                ever_connected = true;
                c
            }
            Err((err, ref_or_miss)) => {
                last_err = err;
                if ref_or_miss && !ever_connected && steady_now_ms() >= crash_deadline {
                    return ProbeOutcome {
                        ok: false,
                        daemon_id: 0,
                        verified_holders: 0,
                        reason: format!("boot_crash_or_no_socket: {last_err}"),
                        running_sha256: String::new(),
                    };
                }
                thread::sleep(Duration::from_millis(50));
                continue;
            }
        };

        // 1. Hello / Welcome
        let w = match ipc.call(
            Message::Hello(Hello {
                version: PROTOCOL_VERSION,
                client_name: "side2-updater-probe".into(),
            }),
            attempt_deadline,
        ) {
            Ok(Message::Welcome(w)) => w,
            Ok(_) => {
                last_err = "unexpected Hello reply".into();
                thread::sleep(Duration::from_millis(50));
                continue;
            }
            Err(e) => {
                last_err = format!("hello failed: {e}");
                thread::sleep(Duration::from_millis(50));
                continue;
            }
        };

        if prev_daemon_id != 0 && w.daemon_id.0 == prev_daemon_id {
            last_err = "old daemon still answering".into();
            thread::sleep(Duration::from_millis(50));
            continue;
        }

        // 2. WorkspaceGet
        if let Err(e) = ipc.call(Message::WorkspaceGet(WorkspaceGet {}), attempt_deadline) {
            last_err = format!("workspace_get failed: {e}");
            thread::sleep(Duration::from_millis(50));
            continue;
        }

        // 3. TerminalList + verify all expected holders are alive & attachable
        let terms = match ipc.call(Message::TerminalList(TerminalList {}), attempt_deadline) {
            Ok(Message::TerminalListing(l)) => l.terminals,
            Ok(_) => {
                last_err = "unexpected TerminalList reply".into();
                thread::sleep(Duration::from_millis(50));
                continue;
            }
            Err(e) => {
                last_err = format!("terminal_list failed: {e}");
                thread::sleep(Duration::from_millis(50));
                continue;
            }
        };

        let mut missing = Vec::new();
        let mut verified = 0usize;
        for &sid in expected_sessions {
            let alive = terms
                .iter()
                .find(|t| t.session_id.0 == sid)
                .map(|t| t.alive)
                .unwrap_or(false);
            if !alive {
                missing.push(sid);
                continue;
            }
            match ipc.call(
                Message::TerminalAttach(TerminalAttach {
                    session_id: SessionId(sid),
                    last_seen_generation: Default::default(),
                }),
                attempt_deadline,
            ) {
                Ok(Message::TerminalFrame(_)) => verified += 1,
                _ => missing.push(sid),
            }
        }
        if !missing.is_empty() {
            return ProbeOutcome {
                ok: false,
                daemon_id: w.daemon_id.0,
                verified_holders: verified,
                reason: format!("missing_expected_holders: {:?}", missing),
                running_sha256: String::new(),
            };
        }

        // 4. Stability window: sleep stability_ms then Ping + WorkspaceGet
        if stability_ms > 0 {
            thread::sleep(Duration::from_millis(stability_ms));
        }
        let stab_deadline = steady_now_ms().saturating_add(2500);
        if let Err(e) = ipc.call(
            Message::Ping(Ping {
                nonce: wall_now_ms(),
                sent_ms: steady_now_ms(),
            }),
            stab_deadline,
        ) {
            return ProbeOutcome {
                ok: false,
                daemon_id: w.daemon_id.0,
                verified_holders: verified,
                reason: format!("stability_ping_failed: {e}"),
                running_sha256: String::new(),
            };
        }
        if let Err(e) = ipc.call(Message::WorkspaceGet(WorkspaceGet {}), stab_deadline) {
            return ProbeOutcome {
                ok: false,
                daemon_id: w.daemon_id.0,
                verified_holders: verified,
                reason: format!("stability_workspace_failed: {e}"),
                running_sha256: String::new(),
            };
        }

        return ProbeOutcome {
            ok: true,
            daemon_id: w.daemon_id.0,
            verified_holders: verified,
            reason: String::new(),
            running_sha256: peer_exe_sha256(ipc.fd.as_raw_fd()),
        };
    }
}

fn run_restart_cmd(restart_cmd: &str, timeout_ms: u64) -> Result<(), String> {
    let argv = if restart_cmd.is_empty() {
        vec![
            "systemctl".into(),
            "--user".into(),
            "restart".into(),
            "side2d.service".into(),
        ]
    } else {
        vec!["/bin/sh".into(), "-c".into(), restart_cmd.to_string()]
    };
    let r = run_command_bounded(&argv, &[], timeout_ms, false);
    if !r.started {
        return Err(format!("restart_cmd failed to start: {}", r.error));
    }
    if r.timed_out {
        return Err(format!("restart_cmd timed out: {}", r.error));
    }
    if r.exit_code != Some(0) {
        return Err(format!(
            "restart_cmd exited {:?} (sig {:?}): {}",
            r.exit_code,
            r.term_signal,
            r.output.trim()
        ));
    }
    Ok(())
}

fn read_current_link(release_root: &Path) -> Option<String> {
    fs::read_link(release_root.join("current"))
        .ok()
        .map(|p| p.to_string_lossy().into_owned())
}

fn read_last_good(release_root: &Path) -> Option<String> {
    fs::read_to_string(release_root.join("last_good"))
        .ok()
        .map(|s| s.trim().to_string())
        .filter(|s| !s.is_empty())
}

fn emit_json(v: Value, code: i32) -> i32 {
    println!(
        "{}",
        serde_json::to_string_pretty(&v).unwrap_or_else(|_| "{}".into())
    );
    code
}

pub fn run_updater_main(args: &[String]) -> i32 {
    if args.len() < 2 || args[1] == "--help" || args[1] == "-h" {
        eprintln!(
            "side2d updater <apply|resume|status|unquarantine> [options...]\n\
  apply --candidate <bin> --sha256 <hex> [--release-id <id>] [--release-root <dir>] [--state-dir <dir>] [--socket <sock>] [--restart-cmd <sh>] [--self-check-cmd <sh> | --no-self-check] [--crash-detect-ms N] [--ready-timeout-ms N] [--stability-ms N]\n\
  resume [--release-root <dir>] [--state-dir <dir>] [--socket <sock>] [--restart-cmd <sh>] [--crash-detect-ms N] [--ready-timeout-ms N] [--stability-ms N]\n\
  status [--release-root <dir>] [--state-dir <dir>]\n\
  unquarantine --sha256 <hex> [--release-root <dir>] [--state-dir <dir>]"
        );
        return 0;
    }

    let sub = args[1].as_str();
    let mut candidate = String::new();
    let mut expected_sha = String::new();
    let mut release_id = String::new();
    let mut release_root = default_release_root();
    let mut state_dir = default_state();
    let mut socket_path = default_socket();
    let mut restart_cmd = std::env::var("SIDE2_UPDATER_RESTART_CMD").unwrap_or_default();
    let mut self_check_cmd = String::new();
    let mut no_self_check = false;
    let mut crash_detect_ms = 5000u64;
    let mut ready_timeout_ms = 15_000u64;
    let mut stability_ms = 1000u64;

    let mut i = 2usize;
    while i < args.len() {
        let a = args[i].as_str();
        i += 1;
        let next = |i: &mut usize| -> Result<String, String> {
            if *i >= args.len() {
                return Err(format!("missing value for {a}"));
            }
            let v = args[*i].clone();
            *i += 1;
            Ok(v)
        };
        let res: Result<(), String> = match a {
            "--candidate" => next(&mut i).map(|v| candidate = v),
            "--sha256" => next(&mut i).map(|v| expected_sha = v),
            "--release-id" => next(&mut i).map(|v| release_id = v),
            "--release-root" => next(&mut i).map(|v| release_root = PathBuf::from(v)),
            "--state-dir" => next(&mut i).map(|v| state_dir = PathBuf::from(v)),
            "--socket" => next(&mut i).map(|v| socket_path = PathBuf::from(v)),
            "--restart-cmd" => next(&mut i).map(|v| restart_cmd = v),
            "--self-check-cmd" => next(&mut i).map(|v| self_check_cmd = v),
            "--no-self-check" => {
                no_self_check = true;
                Ok(())
            }
            "--crash-detect-ms" => next(&mut i).and_then(|v| {
                crash_detect_ms = v.parse().map_err(|_| "invalid --crash-detect-ms".to_string())?;
                Ok(())
            }),
            "--ready-timeout-ms" => next(&mut i).and_then(|v| {
                ready_timeout_ms = v.parse().map_err(|_| "invalid --ready-timeout-ms".to_string())?;
                Ok(())
            }),
            "--stability-ms" => next(&mut i).and_then(|v| {
                stability_ms = v.parse().map_err(|_| "invalid --stability-ms".to_string())?;
                Ok(())
            }),
            _ => Err(format!("unknown updater option: {a}")),
        };
        if let Err(e) = res {
            return emit_json(json!({"ok": false, "error": e}), 1);
        }
    }

    let lock_path = release_root.join("updater.lock");

    match sub {
        "status" => {
            let lock_held = match UpdaterLock::try_acquire(&lock_path) {
                Ok(Some(_guard)) => false,
                Ok(None) => true,
                Err(_) => false,
            };
            let current = read_current_link(&release_root);
            let last_good = read_last_good(&release_root);
            let pending_tx = PendingTx::load(&release_root)
                .ok()
                .flatten()
                .map(|t| t.to_json())
                .unwrap_or(Value::Null);
            emit_json(
                json!({
                    "ok": true,
                    "release_root": release_root.to_string_lossy(),
                    "state_dir": state_dir.to_string_lossy(),
                    "current": current,
                    "last_good": last_good,
                    "lock_held": lock_held,
                    "pending_tx": pending_tx,
                }),
                0,
            )
        }
        "apply" => {
            let _lock = match UpdaterLock::try_acquire(&lock_path) {
                Ok(Some(l)) => l,
                Ok(None) => {
                    return emit_json(
                        json!({"ok": false, "error": "updater_busy", "message": "another updater is active"}),
                        1,
                    );
                }
                Err(e) => return emit_json(json!({"ok": false, "error": e}), 1),
            };

            // Refuse to clobber an unfinished transaction.
            if let Ok(Some(prev_tx)) = PendingTx::load(&release_root) {
                if !prev_tx.is_terminal() {
                    return emit_json(
                        json!({
                            "ok": false,
                            "error": "pending_tx_unfinished",
                            "state": prev_tx.state,
                            "tx_id": prev_tx.tx_id,
                        }),
                        1,
                    );
                }
            }

            if candidate.is_empty() {
                return emit_json(json!({"ok": false, "error": "missing --candidate"}), 1);
            }
            let Some(sha) = normalize_sha256(&expected_sha) else {
                return emit_json(json!({"ok": false, "error": "invalid_sha256"}), 1);
            };
            match is_quarantined(&state_dir, &sha) {
                Ok(false) => {}
                Ok(true) => {
                    return emit_json(
                        json!({
                            "ok": false,
                            "error": "candidate_quarantined",
                            "sha256": sha,
                        }),
                        1,
                    );
                }
                // Without the record of what is quarantined, nothing is applied.
                Err(e) => return emit_json(json!({"ok": false, "error": e}), 1),
            }

            let cand_path = PathBuf::from(&candidate);
            let dig = match hash_file_streaming(&cand_path, MAX_RELEASE_BINARY_BYTES) {
                Ok(d) => d,
                Err(e) => {
                    return emit_json(
                        json!({"ok": false, "error": "candidate_read_failed", "detail": e.message}),
                        1,
                    );
                }
            };
            if dig.sha256_hex != sha {
                return emit_json(
                    json!({
                        "ok": false,
                        "error": "sha256_mismatch",
                        "expected": sha,
                        "actual": dig.sha256_hex,
                    }),
                    1,
                );
            }

            if release_id.is_empty() {
                release_id = format!("rel-{}", &sha[..12]);
            }
            if !valid_release_id(&release_id) {
                return emit_json(json!({"ok": false, "error": "invalid_release_id"}), 1);
            }

            let rel_target = format!("releases/{release_id}");
            let rel_dir = release_root.join(&rel_target);
            if let Err(e) = fs::create_dir_all(&rel_dir) {
                return emit_json(json!({"ok": false, "error": format!("mkdir release dir: {e}")}), 1);
            }
            let staged_bin = rel_dir.join("side2d");
            let data = match fs::read(&cand_path) {
                Ok(b) => b,
                Err(e) => return emit_json(json!({"ok": false, "error": format!("read candidate: {e}")}), 1),
            };
            if let Err(e) = atomic_write_file(&staged_bin, &data, 0o755) {
                return emit_json(json!({"ok": false, "error": e}), 1);
            }
            let _ = fs::set_permissions(&staged_bin, fs::Permissions::from_mode(0o755));
            let sha_line = format!("{sha}  side2d\n");
            if let Err(e) = atomic_write_file(&rel_dir.join("sha256"), sha_line.as_bytes(), 0o644) {
                return emit_json(json!({"ok": false, "error": e}), 1);
            }

            // Prepare: run inert --self-check before touching current or restarting.
            if !no_self_check {
                let sc_argv = if !self_check_cmd.is_empty() {
                    vec!["/bin/sh".into(), "-c".into(), self_check_cmd.clone()]
                } else {
                    vec![
                        staged_bin.to_string_lossy().into_owned(),
                        "--self-check".into(),
                        "--checkpoint".into(),
                        state_dir.to_string_lossy().into_owned(),
                    ]
                };
                let extra_env = [
                    ("SIDE2_CANDIDATE_BIN", staged_bin.to_string_lossy().into_owned()),
                    ("SIDE2_STATE_DIR", state_dir.to_string_lossy().into_owned()),
                    ("SIDE2_RELEASE_ROOT", release_root.to_string_lossy().into_owned()),
                    ("SIDE2_CHECKPOINT_DIR", state_dir.to_string_lossy().into_owned()),
                ];
                let r = run_command_bounded(&sc_argv, &extra_env, 10_000, true);
                if !r.started || r.timed_out || r.exit_code != Some(0) {
                    let _ = quarantine_sha256(&state_dir, &sha, "self_check_failed");
                    return emit_json(
                        json!({
                            "ok": false,
                            "action": "aborted",
                            "reason": "self_check_failed",
                            "quarantined_sha256": sha,
                            "output": r.output.trim(),
                        }),
                        1,
                    );
                }
            }

            // Record last_good & current running daemon snapshot.
            let prev_current = read_current_link(&release_root).unwrap_or_default();
            let (prev_daemon_id, expected_sessions) = query_running_daemon(&socket_path, &state_dir);
            if !prev_current.is_empty() && prev_current != rel_target {
                let _ = atomic_write_file(
                    &release_root.join("last_good"),
                    format!("{prev_current}\n").as_bytes(),
                    0o644,
                );
            }

            let now = wall_now_ms();
            let mut tx = PendingTx {
                tx_id: format!("tx-{}", hex_encode(&random_bytes(8))),
                state: "switching".into(),
                candidate_release: rel_target.clone(),
                candidate_sha256: sha.clone(),
                last_good_release: prev_current.clone(),
                expected_session_ids: expected_sessions.clone(),
                prev_daemon_id,
                started_at_ms: now,
                updated_at_ms: now,
                attempts: 1,
                last_error: String::new(),
            };
            if let Err(e) = tx.save(&release_root) {
                return emit_json(json!({"ok": false, "error": e}), 1);
            }

            // Atomic current symlink swap
            if let Err(e) = atomic_replace_symlink(&release_root.join("current"), &rel_target) {
                tx.state = "aborted".into();
                tx.last_error = e.clone();
                let _ = tx.save(&release_root);
                return emit_json(json!({"ok": false, "action": "aborted", "error": e}), 1);
            }

            tx.state = "probing".into();
            let _ = tx.save(&release_root);

            let restart_err = run_restart_cmd(&restart_cmd, 15_000).err();
            let probe = if let Some(re) = restart_err {
                ProbeOutcome {
                    ok: false,
                    daemon_id: 0,
                    verified_holders: 0,
                    reason: re,
                    running_sha256: String::new(),
                }
            } else {
                probe_daemon(
                    &socket_path,
                    &expected_sessions,
                    prev_daemon_id,
                    crash_detect_ms,
                    ready_timeout_ms,
                    stability_ms,
                )
            };

            if probe.ok {
                tx.state = "committed".into();
                tx.last_error.clear();
                let _ = tx.save(&release_root);
                return emit_json(
                    json!({
                        "ok": true,
                        "action": "committed",
                        "tx_id": tx.tx_id,
                        "release_id": release_id,
                        "release_target": rel_target,
                        "sha256": sha,
                        "prev_daemon_id": prev_daemon_id,
                        "new_daemon_id": probe.daemon_id,
                        "verified_holders": probe.verified_holders,
                        "running_sha256": probe.running_sha256,
                        "running_build_matches": probe.running_sha256 == sha,
                    }),
                    0,
                );
            }

            // Rollback + Quarantine!
            let _ = quarantine_sha256(&state_dir, &sha, &probe.reason);
            tx.state = "rolling_back".into();
            tx.last_error = probe.reason.clone();
            let _ = tx.save(&release_root);

            let mut restored_ok = false;
            let mut restored_holders = 0usize;
            let mut restored_daemon_id = 0u64;
            if !prev_current.is_empty() && safe_release_target(&prev_current) {
                if atomic_replace_symlink(&release_root.join("current"), &prev_current).is_ok()
                    && run_restart_cmd(&restart_cmd, 15_000).is_ok()
                {
                    let rb_probe = probe_daemon(
                        &socket_path,
                        &expected_sessions,
                        0,
                        crash_detect_ms,
                        ready_timeout_ms,
                        stability_ms,
                    );
                    restored_ok = rb_probe.ok;
                    restored_holders = rb_probe.verified_holders;
                    restored_daemon_id = rb_probe.daemon_id;
                }
            }
            tx.state = if restored_ok {
                "rolled_back".into()
            } else {
                "halted_manual_repair".into()
            };
            let _ = tx.save(&release_root);

            emit_json(
                json!({
                    "ok": false,
                    "action": "rolled_back",
                    "reason": probe.reason,
                    "quarantined_sha256": sha,
                    "restored_release": prev_current,
                    "restored_ok": restored_ok,
                    "restored_daemon_id": restored_daemon_id,
                    "verified_holders": restored_holders,
                }),
                1,
            )
        }
        "resume" => {
            let _lock = match UpdaterLock::try_acquire(&lock_path) {
                Ok(Some(l)) => l,
                Ok(None) => {
                    return emit_json(
                        json!({"ok": false, "error": "updater_busy"}),
                        1,
                    );
                }
                Err(e) => return emit_json(json!({"ok": false, "error": e}), 1),
            };

            let mut tx = match PendingTx::load(&release_root) {
                Ok(Some(t)) => t,
                Ok(None) => {
                    return emit_json(json!({"ok": true, "action": "noop", "reason": "no_pending_tx"}), 0);
                }
                Err(e) => return emit_json(json!({"ok": false, "error": e}), 1),
            };
            if tx.is_terminal() {
                return emit_json(
                    json!({"ok": true, "action": "noop", "state": tx.state, "tx_id": tx.tx_id}),
                    0,
                );
            }
            if tx.attempts >= 2 {
                tx.state = "halted_manual_repair".into();
                tx.last_error = "max_recovery_attempts_exceeded".into();
                let _ = tx.save(&release_root);
                return emit_json(
                    json!({
                        "ok": false,
                        "action": "halted_manual_repair",
                        "reason": "max_recovery_attempts_exceeded",
                        "tx_id": tx.tx_id,
                        "attempts": tx.attempts,
                    }),
                    2,
                );
            }

            tx.attempts += 1;
            let was_rolling_back = tx.state == "rolling_back";

            // An interruption says nothing about the candidate. Look at what
            // is installed and running before deciding its fate.
            let current = read_current_link(&release_root).unwrap_or_default();
            let (running_daemon, _) = query_running_daemon(&socket_path, &state_dir);
            if running_daemon != 0 {
                let health = probe_daemon(
                    &socket_path,
                    &tx.expected_session_ids,
                    0,
                    crash_detect_ms,
                    ready_timeout_ms,
                    stability_ms,
                );
                if health.ok && current == tx.candidate_release {
                    // The switch completed and the candidate is serving
                    // with every session it should have.
                    tx.state = "committed".into();
                    tx.last_error.clear();
                    let _ = tx.save(&release_root);
                    return emit_json(
                        json!({
                            "ok": true,
                            "action": "committed",
                            "resumed": true,
                            "tx_id": tx.tx_id,
                            "release_target": tx.candidate_release,
                            "new_daemon_id": health.daemon_id,
                            "verified_holders": health.verified_holders,
                            "running_sha256": health.running_sha256,
                            "running_build_matches": health.running_sha256 == tx.candidate_sha256,
                        }),
                        0,
                    );
                }
                if health.ok && !current.is_empty() {
                    // Another release is installed and healthy: either the
                    // switch never happened, or the rollback had already
                    // restored it. Nothing to undo.
                    let action = if was_rolling_back { "rolled_back" } else { "aborted" };
                    tx.state = action.into();
                    if !was_rolling_back {
                        tx.last_error = "interrupted_before_switch".into();
                    }
                    let _ = tx.save(&release_root);
                    return emit_json(
                        json!({
                            "ok": true,
                            "action": action,
                            "resumed": true,
                            "tx_id": tx.tx_id,
                            "current_release": current,
                            "new_daemon_id": health.daemon_id,
                            "verified_holders": health.verified_holders,
                        }),
                        0,
                    );
                }
            }

            tx.state = "rolling_back".into();
            let _ = tx.save(&release_root);

            // The candidate is installed and is not serving properly.
            if !tx.candidate_sha256.is_empty() && current == tx.candidate_release {
                let _ = quarantine_sha256(&state_dir, &tx.candidate_sha256, "interrupted_upgrade_unhealthy");
            }

            let restore_target = if !tx.last_good_release.is_empty() {
                tx.last_good_release.clone()
            } else {
                read_last_good(&release_root).unwrap_or_default()
            };
            if restore_target.is_empty()
                || !safe_release_target(&restore_target)
                || !resolve_release_dir(&release_root, &restore_target)
                    .join("side2d")
                    .exists()
            {
                tx.state = "halted_manual_repair".into();
                tx.last_error = "missing_last_good_release".into();
                let _ = tx.save(&release_root);
                return emit_json(
                    json!({
                        "ok": false,
                        "action": "halted_manual_repair",
                        "reason": "missing_last_good_release",
                    }),
                    2,
                );
            }

            if let Err(e) = atomic_replace_symlink(&release_root.join("current"), &restore_target) {
                tx.last_error = e.clone();
                let _ = tx.save(&release_root);
                return emit_json(json!({"ok": false, "error": e}), 1);
            }
            if let Err(e) = run_restart_cmd(&restart_cmd, 15_000) {
                tx.last_error = e.clone();
                let _ = tx.save(&release_root);
                return emit_json(json!({"ok": false, "error": e}), 1);
            }
            let probe = probe_daemon(
                &socket_path,
                &tx.expected_session_ids,
                0,
                crash_detect_ms,
                ready_timeout_ms,
                stability_ms,
            );
            if probe.ok {
                tx.state = "rolled_back".into();
                tx.last_error.clear();
                let _ = tx.save(&release_root);
                emit_json(
                    json!({
                        "ok": true,
                        "action": "rolled_back",
                        "resumed": true,
                        "tx_id": tx.tx_id,
                        "restored_release": restore_target,
                        "quarantined_sha256": tx.candidate_sha256,
                        "new_daemon_id": probe.daemon_id,
                        "verified_holders": probe.verified_holders,
                    }),
                    0,
                )
            } else {
                tx.last_error = probe.reason.clone();
                let _ = tx.save(&release_root);
                emit_json(
                    json!({
                        "ok": false,
                        "action": "resume_failed",
                        "reason": probe.reason,
                        "restored_release": restore_target,
                    }),
                    1,
                )
            }
        }
        "unquarantine" => {
            let _lock = match UpdaterLock::try_acquire(&lock_path) {
                Ok(Some(l)) => l,
                Ok(None) => return emit_json(json!({"ok": false, "error": "updater_busy"}), 1),
                Err(e) => return emit_json(json!({"ok": false, "error": e}), 1),
            };
            let Some(sha) = normalize_sha256(&expected_sha) else {
                return emit_json(json!({"ok": false, "error": "invalid_sha256"}), 1);
            };
            match ReleaseTrustStore::new(&state_dir)
                .and_then(|store| store.release_quarantine(&sha, "operator", wall_now_ms()))
            {
                Ok(was) => emit_json(
                    json!({"ok": true, "sha256": sha, "was_quarantined": was}),
                    0,
                ),
                Err(e) => emit_json(json!({"ok": false, "error": e.message}), 1),
            }
        }
        _ => emit_json(json!({"ok": false, "error": format!("unknown updater subcommand: {sub}")}), 1),
    }
}
