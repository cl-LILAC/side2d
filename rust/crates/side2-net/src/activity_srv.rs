//! Activity observer socket (`<daemon_socket>.activity`) and optional HTTPS
//! push via `/usr/bin/curl` with `memfd_create` header secret (`daemon/activity.cpp`).

use std::ffi::CString;
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::fs::MetadataExt;
use std::path::{Path, PathBuf};

use rustix::event::epoll;
use side2_core::log_warn;
use side2_vt::steady_now_ms;

use crate::unix_io::{accept_unix_nonblock, bind_unix_listener, Epoll};

const PUSH_INTERVAL_MS: u64 = 10_000;
const CURL_TIMEOUT_S: u64 = 8;
const CURL_KILL_MS: u64 = 12_000;
const MAX_READERS: usize = 32;

struct ActivityReader {
    fd: OwnedFd,
    data: Vec<u8>,
    offset: usize,
}

struct PushConfig {
    url: String,
    ca_file: PathBuf,
    token_file: PathBuf,
}

pub struct ActivityServer {
    enabled: bool,
    sock_path: PathBuf,
    listener: Option<OwnedFd>,
    readers: Vec<ActivityReader>,
    push_cfg: Option<PushConfig>,
    last_push_ms: u64,
    last_sent_body: String,
    curl_pid: libc::pid_t,
    curl_started_ms: u64,
}

impl ActivityServer {
    pub fn new(daemon_socket: &Path) -> Self {
        let enabled = std::env::var("SIDE2_ACTIVITY").as_deref() == Ok("1");
        let mut sock_os = daemon_socket.as_os_str().to_os_string();
        sock_os.push(".activity");
        let sock_path = PathBuf::from(sock_os);
        let push_cfg = if enabled { load_push_config() } else { None };
        Self {
            enabled,
            sock_path,
            listener: None,
            readers: Vec::new(),
            push_cfg,
            last_push_ms: 0,
            last_sent_body: String::new(),
            curl_pid: 0,
            curl_started_ms: 0,
        }
    }

    pub fn is_listener(&self, fd: RawFd) -> bool {
        self.listener.as_ref().is_some_and(|l| l.as_raw_fd() == fd)
    }

    pub fn socket_path(&self) -> &Path {
        &self.sock_path
    }

    pub fn start(&mut self, ep: &Epoll) {
        if !self.enabled {
            return;
        }
        match bind_unix_listener(&self.sock_path, 16) {
            Ok(fd) => {
                if let Err(e) = ep.add(fd.as_raw_fd(), epoll::EventFlags::IN) {
                    log_warn("activity", &format!("epoll add failed: {e}"));
                    return;
                }
                self.listener = Some(fd);
            }
            Err(e) => {
                log_warn("activity", &format!("bind failed: {e}"));
            }
        }
    }

    pub fn stop(&mut self, ep: &Epoll) {
        if let Some(l) = self.listener.take() {
            ep.delete(l.as_raw_fd());
        }
        for r in self.readers.drain(..) {
            ep.delete(r.fd.as_raw_fd());
        }
        if self.curl_pid > 0 {
            unsafe {
                libc::kill(self.curl_pid, libc::SIGKILL);
            }
            self.curl_pid = 0;
        }
        if self.enabled {
            let _ = fs::remove_file(&self.sock_path);
        }
    }

    pub fn owns_fd(&self, fd: RawFd) -> bool {
        if self.listener.as_ref().map(|l| l.as_raw_fd()) == Some(fd) {
            return true;
        }
        self.readers.iter().any(|r| r.fd.as_raw_fd() == fd)
    }

    pub fn on_event(
        &mut self,
        ep: &Epoll,
        fd: RawFd,
        flags: epoll::EventFlags,
        snapshot_fn: &dyn Fn() -> String,
    ) {
        if self.listener.as_ref().map(|l| l.as_raw_fd()) == Some(fd) {
            while let Some(client) = accept_unix_nonblock(ep, fd, "activity") {
                if self.readers.len() >= MAX_READERS {
                    continue;
                }
                let body = snapshot_fn();
                if body.is_empty() {
                    continue;
                }
                let mut reader = ActivityReader {
                    fd: client,
                    data: body.into_bytes(),
                    offset: 0,
                };
                if !flush_reader(&mut reader) {
                    let rfd = reader.fd.as_raw_fd();
                    if ep.add(rfd, epoll::EventFlags::OUT).is_ok() {
                        self.readers.push(reader);
                    }
                }
            }
            return;
        }

        if let Some(pos) = self.readers.iter().position(|r| r.fd.as_raw_fd() == fd) {
            let done = flags.contains(epoll::EventFlags::ERR)
                || flags.contains(epoll::EventFlags::HUP)
                || flush_reader(&mut self.readers[pos]);
            if done {
                ep.delete(fd);
                self.readers.remove(pos);
            }
        }
    }

    pub fn push_due(&mut self, now_ms: u64) -> bool {
        if !self.enabled {
            return false;
        }
        if self.curl_pid > 0 && now_ms.saturating_sub(self.curl_started_ms) >= CURL_KILL_MS {
            unsafe {
                libc::kill(self.curl_pid, libc::SIGKILL);
            }
        }
        if self.push_cfg.is_none() {
            return false;
        }
        if self.curl_pid > 0 {
            return false;
        }
        if self.last_push_ms != 0 && now_ms.saturating_sub(self.last_push_ms) < PUSH_INTERVAL_MS {
            return false;
        }
        true
    }

    pub fn push(&mut self, now_ms: u64, body: String) {
        let Some(cfg) = self.push_cfg.as_ref() else {
            return;
        };
        self.last_push_ms = now_ms;
        if body.is_empty() || body == self.last_sent_body {
            return;
        }
        if let Some(pid) = spawn_curl_push(cfg, &body) {
            self.curl_pid = pid;
            self.curl_started_ms = now_ms;
            self.last_sent_body = body;
        }
    }

    pub fn reaped(&mut self, pid: libc::pid_t, status: i32) -> bool {
        if self.curl_pid > 0 && self.curl_pid == pid {
            self.curl_pid = 0;
            if status != 0 {
                // Force retry on next interval.
                self.last_sent_body.clear();
            }
            return true;
        }
        false
    }

    pub fn next_timeout_ms(&self, now_ms: u64) -> Option<u64> {
        if !self.enabled || self.push_cfg.is_none() {
            return None;
        }
        if self.curl_pid > 0 {
            let end = self.curl_started_ms.saturating_add(CURL_KILL_MS);
            return Some(end.saturating_sub(now_ms));
        }
        if self.last_push_ms == 0 {
            return Some(100);
        }
        let next = self.last_push_ms.saturating_add(PUSH_INTERVAL_MS);
        Some(next.saturating_sub(now_ms))
    }
}

fn flush_reader(reader: &mut ActivityReader) -> bool {
    while reader.offset < reader.data.len() {
        let slice = &reader.data[reader.offset..];
        let n = unsafe {
            libc::send(
                reader.fd.as_raw_fd(),
                slice.as_ptr().cast::<libc::c_void>(),
                slice.len(),
                libc::MSG_NOSIGNAL,
            )
        };
        if n > 0 {
            reader.offset += n as usize;
        } else if n < 0 {
            let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
            if err == libc::EINTR {
                continue;
            }
            if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                return false;
            }
            return true;
        } else {
            return true;
        }
    }
    true
}

fn load_push_config() -> Option<PushConfig> {
    let url = std::env::var("SIDE2_ACTIVITY_URL").ok()?;
    let ca = std::env::var("SIDE2_ACTIVITY_CA_FILE").ok()?;
    let tok = std::env::var("SIDE2_ACTIVITY_TOKEN_FILE").ok()?;
    if !url.starts_with("https://") || ca.is_empty() || tok.is_empty() {
        return None;
    }
    Some(PushConfig {
        url,
        ca_file: PathBuf::from(ca),
        token_file: PathBuf::from(tok),
    })
}

fn read_token_file(path: &Path) -> Option<String> {
    let meta = fs::symlink_metadata(path).ok()?;
    if !meta.file_type().is_file() {
        return None;
    }
    let mode = meta.mode() & 0o777;
    if (mode & 0o077) != 0 {
        return None;
    }
    let uid = unsafe { libc::geteuid() };
    if meta.uid() != uid {
        return None;
    }
    let raw = fs::read_to_string(path).ok()?;
    let tok = raw.trim().to_string();
    if tok.len() < 32 || tok.len() > 256 {
        return None;
    }
    if !tok.bytes().all(|b| (0x21..=0x7e).contains(&b)) {
        return None;
    }
    Some(tok)
}

fn create_memfd_with_bytes(name: &str, data: &[u8]) -> Option<OwnedFd> {
    let cname = CString::new(name).ok()?;
    let fd = unsafe { libc::memfd_create(cname.as_ptr(), libc::MFD_CLOEXEC) };
    if fd < 0 {
        return None;
    }
    let owned = unsafe { OwnedFd::from_raw_fd(fd) };
    let mut off = 0usize;
    while off < data.len() {
        let n = unsafe {
            libc::write(
                owned.as_raw_fd(),
                data[off..].as_ptr().cast::<libc::c_void>(),
                data.len() - off,
            )
        };
        if n <= 0 {
            if n < 0 && io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            return None;
        }
        off += n as usize;
    }
    if unsafe { libc::lseek(owned.as_raw_fd(), 0, libc::SEEK_SET) } < 0 {
        return None;
    }
    Some(owned)
}

fn spawn_curl_push(cfg: &PushConfig, body: &str) -> Option<libc::pid_t> {
    let token = read_token_file(&cfg.token_file)?;
    let body_fd = create_memfd_with_bytes("side2-activity-body", body.as_bytes())?;
    let hdr = format!("Authorization: Bearer {token}\n");
    let hdr_fd = create_memfd_with_bytes("side2-activity-hdr", hdr.as_bytes())?;

    let curl_path = CString::new("/usr/bin/curl").ok()?;
    let args = [
        CString::new("curl").ok()?,
        CString::new("-sS").ok()?,
        CString::new("-f").ok()?,
        CString::new("--max-time").ok()?,
        CString::new(CURL_TIMEOUT_S.to_string()).ok()?,
        CString::new("-X").ok()?,
        CString::new("PUT").ok()?,
        CString::new("--cacert").ok()?,
        CString::new(cfg.ca_file.to_string_lossy().as_bytes()).ok()?,
        CString::new("-H").ok()?,
        CString::new("Content-Type: application/json").ok()?,
        CString::new("-H").ok()?,
        CString::new("@/dev/fd/3").ok()?,
        CString::new("--data-binary").ok()?,
        CString::new("@-").ok()?,
        CString::new(cfg.url.as_str()).ok()?,
    ];
    let mut ptrs: Vec<*const libc::c_char> = args.iter().map(|s| s.as_ptr()).collect();
    ptrs.push(std::ptr::null());

    let pid = unsafe { libc::fork() };
    if pid < 0 {
        return None;
    }
    if pid == 0 {
        unsafe {
            let mut empty: libc::sigset_t = std::mem::zeroed();
            libc::sigemptyset(&mut empty);
            libc::sigprocmask(libc::SIG_SETMASK, &empty, std::ptr::null_mut());

            let _ = libc::dup2(body_fd.as_raw_fd(), 0);
            let _ = libc::dup2(hdr_fd.as_raw_fd(), 3);
            let devnull = libc::open(c"/dev/null".as_ptr(), libc::O_WRONLY);
            if devnull >= 0 {
                let _ = libc::dup2(devnull, 1);
                let _ = libc::dup2(devnull, 2);
                if devnull > 3 {
                    libc::close(devnull);
                }
            }
            for fd in 4..64 {
                libc::close(fd);
            }
            libc::execv(curl_path.as_ptr(), ptrs.as_ptr());
            libc::_exit(127);
        }
    }
    let _ = steady_now_ms();
    Some(pid)
}
