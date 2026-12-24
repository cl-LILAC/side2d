//! Linux `inotify` transcript watcher (`TranscriptWatch`/`TranscriptUnwatch`),
//! `tail_transcript`, and `find_transcript` matching `daemon/transcript_watch.cpp`
//! and `daemon/server.cpp`.

use std::collections::{BTreeMap, BTreeSet};
use std::ffi::CString;
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::fs::MetadataExt;
use std::path::{Component, Path, PathBuf};
use std::time::{Instant, SystemTime};

use side2_proto::{
    ErrorCode, Problem, TranscriptChunk, TranscriptFind, TranscriptPath, TranscriptTail,
    TranscriptUpdate, WireBytes,
};

const CLAUDE_ROOT: &str = ".claude/projects";
const CODEX_ROOT: &str = ".codex/sessions";
const AGY_ROOT: &str = ".gemini/antigravity-cli/brain";
const AGY_HISTORY: &str = ".gemini/antigravity-cli/history.jsonl";

const WATCH_MASK: u32 = libc::IN_MODIFY
    | libc::IN_CLOSE_WRITE
    | libc::IN_MOVED_TO
    | libc::IN_CREATE
    | libc::IN_DELETE
    | libc::IN_MOVED_FROM
    | libc::IN_DELETE_SELF
    | libc::IN_MOVE_SELF;

pub const MAX_WATCHES_PER_CLIENT: usize = 32;
pub const RECENT_OFFSET: u64 = u64::MAX;
pub const MIN_CHUNK_BYTES: u32 = 4;
pub const MAX_CHUNK_BYTES: u32 = 2 * 1024 * 1024;
pub const DEFAULT_TICK_BUDGET_BYTES: u64 = 4 * 1024 * 1024;

fn daemon_home() -> Result<PathBuf, Problem> {
    if let Ok(env) = std::env::var("HOME") {
        let p = PathBuf::from(&env);
        if p.is_absolute() {
            if let Ok(canon) = fs::canonicalize(&p) {
                return Ok(canon);
            }
        }
    }
    Err(Problem::io("daemon HOME unavailable"))
}

fn lexically_normalize(p: &Path) -> PathBuf {
    let mut out = PathBuf::new();
    for c in p.components() {
        match c {
            Component::CurDir => {}
            Component::ParentDir => {
                out.pop();
            }
            other => out.push(other.as_os_str()),
        }
    }
    out
}

fn weakly_canonical(p: &Path) -> PathBuf {
    if let Ok(c) = fs::canonicalize(p) {
        return c;
    }
    let mut existing = p.to_path_buf();
    let mut tail = Vec::new();
    while !existing.as_os_str().is_empty() {
        if let Ok(c) = fs::canonicalize(&existing) {
            let mut out = c;
            for part in tail.into_iter().rev() {
                out.push(part);
            }
            return lexically_normalize(&out);
        }
        if let Some(name) = existing.file_name() {
            tail.push(name.to_os_string());
        } else {
            break;
        }
        if !existing.pop() {
            break;
        }
    }
    lexically_normalize(p)
}

fn inside(path: &Path, root: &Path) -> bool {
    path != root && path.starts_with(root)
}

// Nanocoder rewrites JSON snapshots. The launcher projects only the current
// conversation into a private, process-specific JSONL stream. Never add the
// session store (or a configurable project directory) to the read allowlist.
fn nanocoder_root() -> Option<PathBuf> {
    fn private(path: &Path) -> bool {
        fs::symlink_metadata(path).is_ok_and(|meta| {
            meta.is_dir() && meta.uid() == unsafe { libc::geteuid() } && meta.mode() & 0o077 == 0
        })
    }
    let runtime = PathBuf::from(std::env::var_os("XDG_RUNTIME_DIR")?);
    if !runtime.is_absolute() || !private(&runtime) {
        return None;
    }
    let root = fs::canonicalize(runtime).ok()?.join("side2-nanocoder");
    private(&root).then_some(root)
}

fn projection_root(path: &Path) -> Option<PathBuf> {
    let dir = path.parent()?;
    if !dir.ends_with("side2-nanocoder") {
        return None;
    }
    let root = nanocoder_root().filter(|root| root == dir)?;
    let name = path.file_name()?.to_str()?;
    let (pid, ticks) = name.strip_suffix(".jsonl")?.split_once('-')?;
    let pid = pid.parse::<i32>().ok()?;
    let ticks = ticks.parse::<u64>().ok()?;
    if pid <= 0
        || ticks == 0
        || name != format!("{pid}-{ticks}.jsonl")
        || crate::proc_probe::process_start_ticks(pid)? != ticks
    {
        return None;
    }
    Some(root)
}

/// Called only with a PID discovered from the live terminal's foreground
/// group. Keep this ephemeral binding separate from the agent recovery ID.
pub fn nanocoder_transcript(pid: i32, start_ms: u64) -> Option<TranscriptMatch> {
    let ticks = crate::proc_probe::process_start_ticks(pid)?;
    if pid <= 0 || start_ms == 0 || crate::proc_probe::process_start_time_ms(pid) != start_ms {
        return None;
    }
    let root = nanocoder_root()?;
    let path = root.join(format!("{pid}-{ticks}.jsonl"));
    let _file = open_transcript_pinned(&root, &path).ok()?;
    Some(TranscriptMatch {
        path: TranscriptPath {
            path: path.to_str()?.to_owned(),
            harness: "nanocoder".into(),
            external_session_id: String::new(),
        },
        timestamp_ms: None,
    })
}

pub fn canonicalize_transcript_path(raw_path: &str) -> Result<(PathBuf, PathBuf), Problem> {
    let home = daemon_home()?;
    if raw_path.is_empty() || raw_path.contains('\0') {
        return Err(Problem::invalid("invalid transcript path"));
    }
    let p = Path::new(raw_path);
    if !p.is_absolute() {
        return Err(Problem::invalid("invalid transcript path"));
    }
    let real = weakly_canonical(p);
    if let Some(root) = projection_root(&real) {
        return Ok((root, real));
    }
    if !(inside(&real, &home.join(CLAUDE_ROOT))
        || inside(&real, &home.join(CODEX_ROOT))
        || inside(&real, &home.join(AGY_ROOT)))
    {
        return Err(Problem::invalid("path outside transcript roots"));
    }
    Ok((home, real))
}

fn open_dir_pinned(home: &Path, dir: &Path) -> Result<OwnedFd, Problem> {
    let chome = CString::new(home.as_os_str().as_encoded_bytes())
        .map_err(|_| Problem::invalid("invalid HOME"))?;
    let raw = unsafe {
        libc::open(
            chome.as_ptr(),
            libc::O_DIRECTORY | libc::O_RDONLY | libc::O_CLOEXEC | libc::O_NOFOLLOW,
        )
    };
    if raw < 0 {
        return Err(Problem::io("cannot open daemon HOME"));
    }
    let mut fd = unsafe { OwnedFd::from_raw_fd(raw) };
    let Ok(rel) = dir.strip_prefix(home) else {
        return Err(Problem::invalid("path outside transcript roots"));
    };
    for comp in rel.components() {
        let Component::Normal(part) = comp else {
            return Err(Problem::invalid("path outside transcript roots"));
        };
        let cpart = CString::new(part.as_encoded_bytes())
            .map_err(|_| Problem::invalid("invalid path component"))?;
        let next = unsafe {
            libc::openat(
                fd.as_raw_fd(),
                cpart.as_ptr(),
                libc::O_DIRECTORY | libc::O_RDONLY | libc::O_CLOEXEC | libc::O_NOFOLLOW,
            )
        };
        if next < 0 {
            let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
            let code = if err == libc::ENOENT {
                ErrorCode::Missing
            } else if err == libc::ELOOP || err == libc::ENOTDIR {
                ErrorCode::Invalid
            } else {
                ErrorCode::Io
            };
            return Err(Problem::new(code, "cannot open transcript directory"));
        }
        fd = unsafe { OwnedFd::from_raw_fd(next) };
    }
    Ok(fd)
}

struct OpenedTranscript {
    fd: OwnedFd,
    info: libc::stat,
}

fn open_transcript_pinned(home: &Path, real: &Path) -> Result<OpenedTranscript, Problem> {
    let parent = real
        .parent()
        .ok_or_else(|| Problem::invalid("invalid transcript path"))?;
    let dir_fd = open_dir_pinned(home, parent)?;
    let name = real
        .file_name()
        .ok_or_else(|| Problem::invalid("invalid transcript path"))?;
    let cname = CString::new(name.as_encoded_bytes())
        .map_err(|_| Problem::invalid("invalid transcript filename"))?;
    let raw = unsafe {
        libc::openat(
            dir_fd.as_raw_fd(),
            cname.as_ptr(),
            libc::O_RDONLY | libc::O_CLOEXEC | libc::O_NOFOLLOW | libc::O_NONBLOCK,
        )
    };
    if raw < 0 {
        let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
        let code = if err == libc::ENOENT {
            ErrorCode::Missing
        } else if err == libc::ELOOP || err == libc::ENOTDIR {
            ErrorCode::Invalid
        } else {
            ErrorCode::Io
        };
        return Err(Problem::new(code, "cannot open transcript path"));
    }
    let fd = unsafe { OwnedFd::from_raw_fd(raw) };
    let mut info: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::fstat(fd.as_raw_fd(), &mut info) } != 0 {
        return Err(Problem::io("cannot stat transcript"));
    }
    if (info.st_mode & libc::S_IFMT) != libc::S_IFREG {
        return Err(Problem::invalid("expected regular transcript file"));
    }
    // For a projection the allowlisted root is the immediate parent,
    // unlike a transcript below HOME. Check the opened file, not its path.
    if home == parent
        && home.ends_with("side2-nanocoder")
        && (info.st_uid != unsafe { libc::geteuid() }
            || info.st_mode & 0o077 != 0
            || info.st_nlink != 1
            || info.st_size > 512 * 1024)
    {
        return Err(Problem::invalid("expected a private Nanocoder snapshot"));
    }
    Ok(OpenedTranscript { fd, info })
}

fn open_transcript_or_history(
    home: &Path,
    path: &Path,
    history: bool,
) -> Result<(PathBuf, OpenedTranscript), Problem> {
    if !path.is_absolute() || path.as_os_str().as_encoded_bytes().contains(&0) {
        return Err(Problem::invalid("invalid transcript path"));
    }
    let real = weakly_canonical(path);
    let ok = if history {
        real == home.join(AGY_HISTORY)
    } else {
        inside(&real, &home.join(CLAUDE_ROOT))
            || inside(&real, &home.join(CODEX_ROOT))
            || inside(&real, &home.join(AGY_ROOT))
    };
    if !ok {
        return Err(Problem::invalid("path outside transcript roots"));
    }
    let opened = open_transcript_pinned(home, &real)?;
    Ok((real, opened))
}

fn read_incremental(
    fd: RawFd,
    file_size: u64,
    offset: u64,
    max_bytes: u32,
    client_path: &str,
    force_reset: bool,
    recent_window: u32,
    skipping_fragment: &mut bool,
) -> Result<TranscriptUpdate, Problem> {
    let tail = recent_window > 0 && offset == RECENT_OFFSET;
    let truncated = force_reset || (!tail && file_size < offset);
    let mut read_off = if truncated || tail { 0 } else { offset };
    if truncated || tail {
        *skipping_fragment = false;
        if recent_window > 0 && file_size > recent_window as u64 {
            read_off = file_size - recent_window as u64;
            let mut prev = [0u8; 1];
            let r = unsafe {
                libc::pread(
                    fd,
                    prev.as_mut_ptr().cast::<libc::c_void>(),
                    1,
                    (read_off - 1) as libc::off_t,
                )
            };
            *skipping_fragment = r != 1 || prev[0] != b'\n';
        }
    }
    let avail = file_size.saturating_sub(read_off);
    let want = (max_bytes as u64).min(avail) as usize;
    let mut data = vec![0u8; want];
    let mut used = 0usize;
    let mut cur = read_off;
    while used < data.len() {
        let n = unsafe {
            libc::pread(
                fd,
                data[used..].as_mut_ptr().cast::<libc::c_void>(),
                data.len() - used,
                cur as libc::off_t,
            )
        };
        if n < 0 {
            if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            return Err(Problem::io("cannot read transcript"));
        }
        if n == 0 {
            break;
        }
        cur += n as u64;
        used += n as usize;
    }
    data.truncate(used);
    let next_offset = read_off + used as u64;
    if *skipping_fragment {
        if let Some(nl) = data.iter().position(|&b| b == b'\n') {
            data.drain(..=nl);
            *skipping_fragment = false;
        } else {
            data.clear();
        }
    }
    Ok(TranscriptUpdate {
        path: client_path.to_string(),
        data: WireBytes(data),
        next_offset,
        file_size,
        truncated,
    })
}

pub fn tail_transcript(req: &TranscriptTail) -> Result<TranscriptChunk, Problem> {
    let (root, path) = canonicalize_transcript_path(&req.path)?;
    let file = open_transcript_pinned(&root, &path)?;
    let limit = req.max_bytes.clamp(1, 1_048_576) as u64;
    let file_size = file.info.st_size.max(0) as u64;
    let truncated = req.offset > file_size;
    let mut next_offset = if truncated {
        file_size - limit.min(file_size)
    } else {
        req.offset
    };
    let want = limit.min(file_size.saturating_sub(next_offset)) as usize;
    let mut data = vec![0u8; want];
    let mut used = 0usize;
    while used < data.len() {
        let n = unsafe {
            libc::pread(
                file.fd.as_raw_fd(),
                data[used..].as_mut_ptr().cast::<libc::c_void>(),
                data.len() - used,
                next_offset as libc::off_t,
            )
        };
        if n < 0 {
            if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            return Err(Problem::io("cannot read transcript"));
        }
        if n == 0 {
            break;
        }
        next_offset += n as u64;
        used += n as usize;
    }
    data.truncate(used);
    Ok(TranscriptChunk {
        data: WireBytes(data),
        next_offset,
        file_size,
        truncated,
    })
}

pub fn workspace_path(path: &str) -> String {
    let p = Path::new(path);
    if !p.is_absolute() {
        return String::new();
    }
    let mut s = lexically_normalize(p).to_string_lossy().into_owned();
    while s.len() > 1 && s.ends_with('/') {
        s.pop();
    }
    if s == "/var/home" {
        s = "/home".into();
    } else if let Some(rest) = s.strip_prefix("/var/home/") {
        s = format!("/home/{rest}");
    }
    s
}

fn single_name(id: &str) -> bool {
    !id.is_empty() && id != "." && id != ".." && !id.contains('/') && !id.contains('\0')
}

fn stat_mtime_ms(st: &libc::stat) -> u64 {
    if st.st_mtime < 0 {
        0
    } else {
        (st.st_mtime as u64)
            .saturating_mul(1000)
            .saturating_add((st.st_mtime_nsec.max(0) as u64) / 1_000_000)
    }
}

#[derive(serde::Deserialize, PartialEq)]
struct AgyStep {
    step_index: u64,
    #[serde(rename = "type")]
    kind: String,
}

/// Compare the last complete record, not file sizes (the two encodings
/// differ). Bound I/O to the usual tail window and skip large JSON fields.
fn agy_last_step(log: &OpenedTranscript) -> Option<AgyStep> {
    let n = usize::try_from(log.info.st_size).ok()?;
    if n == 0 {
        return None;
    }
    let mut len = 8192.min(n);
    loop {
        let mut buf = vec![0u8; len];
        let used = unsafe {
            libc::pread(
                log.fd.as_raw_fd(),
                buf.as_mut_ptr().cast(),
                len,
                (n - len) as libc::off_t,
            )
        };
        if used != len as isize || buf.pop() != Some(b'\n') {
            return None;
        }
        if let Some(i) = buf.iter().rposition(|&b| b == b'\n') {
            return serde_json::from_slice(&buf[i + 1..]).ok();
        }
        if len == n {
            return serde_json::from_slice(&buf).ok();
        }
        if len >= MAX_CHUNK_BYTES as usize {
            return None;
        }
        len = (len * 2).min(n);
    }
}

fn agy_full_is_current(compact: &OpenedTranscript, full: &OpenedTranscript) -> bool {
    full.info.st_uid == compact.info.st_uid
        && full.info.st_nlink == 1
        && stat_mtime_ms(&full.info) >= stat_mtime_ms(&compact.info)
        && agy_last_step(compact).is_some_and(|step| agy_last_step(full) == Some(step))
}

fn read_first_json_line(fd: RawFd) -> Option<serde_json::Value> {
    let mut buf = [0u8; 8192];
    let mut line = Vec::new();
    let max_line = 4 * 1024 * 1024;
    loop {
        let n = unsafe { libc::read(fd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len()) };
        if n < 0 {
            if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            return None;
        }
        if n == 0 {
            break;
        }
        let chunk = &buf[..n as usize];
        if let Some(nl) = chunk.iter().position(|&b| b == b'\n') {
            if line.len() + nl > max_line {
                return None;
            }
            line.extend_from_slice(&chunk[..nl]);
            break;
        }
        if line.len() + chunk.len() > max_line {
            return None;
        }
        line.extend_from_slice(chunk);
    }
    serde_json::from_slice(&line).ok()
}

/// Process identity for a Codex client whose app server owns the rollout file.
#[derive(Default)]
pub struct CodexOrigin {
    pub start_ms: u64,
    pub owned: BTreeSet<String>,
    pub competing: Vec<u64>,
}

fn in_launch_window(start: u64, timestamp: u64) -> bool {
    start != 0 && (start.saturating_sub(1000)..=start.saturating_add(15_000)).contains(&timestamp)
}

impl CodexOrigin {
    pub fn matches(&self, timestamp: u64) -> bool {
        in_launch_window(self.start_ms, timestamp)
    }

    pub fn unambiguous(&self, timestamp: u64) -> bool {
        self.matches(timestamp)
            && !self
                .competing
                .iter()
                .any(|&start| in_launch_window(start, timestamp))
    }
}

fn utc_millis(value: &serde_json::Value) -> Option<u64> {
    let timestamp = time::OffsetDateTime::parse(
        value.as_str()?,
        &time::format_description::well_known::Rfc3339,
    )
    .ok()?;
    (timestamp.unix_timestamp_nanos() / 1_000_000)
        .try_into()
        .ok()
}

#[derive(Default)]
pub struct TranscriptMatch {
    pub path: TranscriptPath,
    pub timestamp_ms: Option<u64>,
}

/// Find the best matching transcript file for (harness, external session ID, cwd).
pub fn find_transcript(req: &TranscriptFind, earliest_ms: u64) -> TranscriptPath {
    let deadline = Instant::now() + std::time::Duration::from_secs(2);
    find_transcript_until(req, earliest_ms, None, || Instant::now() >= deadline).path
}

pub fn find_transcript_until(
    req: &TranscriptFind,
    earliest_ms: u64,
    origin: Option<&CodexOrigin>,
    expired: impl Fn() -> bool,
) -> TranscriptMatch {
    let h = req.harness.as_str();
    let id = req.external_session_id.as_str();
    let cwd = workspace_path(&req.cwd);
    if (id.is_empty() && h == "codex" && origin.is_some_and(|o| o.start_ms == 0))
        || (!id.is_empty() && !single_name(id))
        || (id.is_empty() && cwd.is_empty())
        || !matches!(h, "claude" | "codex" | "agy")
    {
        return TranscriptMatch::default();
    }
    let Ok(home) = daemon_home() else {
        return TranscriptMatch::default();
    };

    let mut candidates: Vec<(SystemTime, PathBuf, String)> = Vec::new();
    let mut add = |p: PathBuf, cid: String| {
        if let Ok(meta) = fs::metadata(&p) {
            if let Ok(mt) = meta.modified() {
                candidates.push((mt, p, cid));
            }
        }
    };

    if h == "claude" {
        let project_key = |s: &str| -> String {
            s.bytes()
                .map(|b| {
                    if b.is_ascii_alphanumeric() {
                        b as char
                    } else {
                        '-'
                    }
                })
                .collect()
        };
        let key = project_key(&cwd);
        let alias = if cwd == "/home" || cwd.starts_with("/home/") {
            project_key(&format!("/var{cwd}"))
        } else {
            key.clone()
        };
        if let Ok(rd) = fs::read_dir(home.join(CLAUDE_ROOT)) {
            for ent in rd.flatten() {
                if expired() {
                    return TranscriptMatch::default();
                }
                let p = ent.path();
                if !id.is_empty() {
                    add(p.join(format!("{id}.jsonl")), id.to_string());
                } else {
                    let fname = ent.file_name().to_string_lossy().into_owned();
                    if fname == key || fname == alias {
                        if let Ok(prd) = fs::read_dir(&p) {
                            for fe in prd.flatten() {
                                if expired() {
                                    return TranscriptMatch::default();
                                }
                                let fp = fe.path();
                                if fp.extension().and_then(|s| s.to_str()) == Some("jsonl") {
                                    let stem = fp
                                        .file_stem()
                                        .map(|s| s.to_string_lossy().into_owned())
                                        .unwrap_or_default();
                                    add(fp, stem);
                                }
                            }
                        }
                    }
                }
            }
        }
    } else if h == "codex" {
        let mut dirs = vec![home.join(CODEX_ROOT)];
        for digits in [4usize, 2, 2] {
            let mut next = Vec::new();
            for d in &dirs {
                if expired() {
                    return TranscriptMatch::default();
                }
                if let Ok(rd) = fs::read_dir(d) {
                    for ent in rd.flatten() {
                        if expired() {
                            return TranscriptMatch::default();
                        }
                        let name = ent.file_name().to_string_lossy().into_owned();
                        if name.len() == digits && name.bytes().all(|b| b.is_ascii_digit()) {
                            next.push(ent.path());
                        }
                    }
                }
            }
            dirs = next;
        }
        let stamp_end = "rollout-YYYY-MM-DDTHH-MM-SS".len();
        for day in dirs {
            if expired() {
                return TranscriptMatch::default();
            }
            if let Ok(rd) = fs::read_dir(&day) {
                for ent in rd.flatten() {
                    if expired() {
                        return TranscriptMatch::default();
                    }
                    let fp = ent.path();
                    if fp.extension().and_then(|s| s.to_str()) != Some("jsonl") {
                        continue;
                    }
                    let stem = fp
                        .file_stem()
                        .map(|s| s.to_string_lossy().into_owned())
                        .unwrap_or_default();
                    if !stem.starts_with("rollout-") {
                        continue;
                    }
                    let cid = if stem.len() > stamp_end && stem.as_bytes()[stamp_end] == b'-' {
                        stem[stamp_end + 1..].to_string()
                    } else {
                        String::new()
                    };
                    if id.is_empty()
                        || cid == id
                        || (cid.is_empty() && stem.ends_with(&format!("-{id}")))
                    {
                        add(fp, cid);
                    }
                }
            }
        }
    } else {
        // Sort conversations by the ordinary activity log. The larger
        // companion should never change which conversation wins.
        let mut add_agy = |cid: &str| {
            let dir = home.join(AGY_ROOT).join(cid).join(".system_generated/logs");
            let compact = dir.join("transcript.jsonl");
            let candidate = if fs::symlink_metadata(&compact)
                .is_err_and(|e| e.kind() == io::ErrorKind::NotFound)
            {
                dir.join("transcript_full.jsonl")
            } else {
                compact
            };
            add(candidate, cid.to_string());
        };
        if !id.is_empty() {
            if single_name(id) {
                add_agy(id);
            }
        } else if let Ok((_, hist)) = open_transcript_or_history(&home, &home.join(AGY_HISTORY), true)
        {
            let mut content = String::new();
            let mut buf = [0u8; 8192];
            loop {
                let n = unsafe {
                    libc::read(
                        hist.fd.as_raw_fd(),
                        buf.as_mut_ptr().cast::<libc::c_void>(),
                        buf.len(),
                    )
                };
                if n <= 0 || content.len() > 8 * 1024 * 1024 {
                    break;
                }
                content.push_str(&String::from_utf8_lossy(&buf[..n as usize]));
            }
            let mut seen = BTreeSet::new();
            for line in content.lines() {
                if expired() {
                    return TranscriptMatch::default();
                }
                if let Ok(v) = serde_json::from_str::<serde_json::Value>(line) {
                    let cid = v
                        .get("conversationId")
                        .and_then(|x| x.as_str())
                        .unwrap_or("");
                    let ws = v.get("workspace").and_then(|x| x.as_str()).unwrap_or("");
                    if !cid.is_empty()
                        && single_name(cid)
                        && workspace_path(ws) == cwd
                        && seen.insert(cid.to_string())
                    {
                        add_agy(cid);
                    }
                }
            }
        }
    }

    candidates.sort_by(|a, b| b.0.cmp(&a.0).then_with(|| b.1.cmp(&a.1)));

    let mut matched_start = TranscriptMatch::default();
    let mut fallback = None;
    let mut multiple_legacy = false;
    for (_, cand_path, mut cand_id) in candidates {
        if expired() {
            return TranscriptMatch::default();
        }
        let opened = if h == "agy" {
            // A symlink to another conversation must never inherit this ID.
            open_transcript_pinned(&home, &cand_path).map(|file| (cand_path, file))
        } else {
            open_transcript_or_history(&home, &cand_path, false)
        };
        let Ok((mut real, file)) = opened else {
            continue;
        };
        if stat_mtime_ms(&file.info) < earliest_ms {
            break;
        }
        if h == "agy"
            && real.ends_with("transcript_full.jsonl")
            && (file.info.st_nlink != 1 || agy_last_step(&file).is_none())
        {
            continue;
        }
        if h == "agy" && real.ends_with("transcript.jsonl") {
            // The compact log replaces the middle of long replies with a byte
            // count. Use the same conversation's full JSONL when it has
            // caught up. Older clients may only have the compact file.
            let full_path = real.with_file_name("transcript_full.jsonl");
            if let Ok(full) = open_transcript_pinned(&home, &full_path) {
                if agy_full_is_current(&file, &full) {
                    real = full_path;
                }
            }
        }
        if h == "codex" && (id.is_empty() || cand_id != id) {
            let mut matched = String::new();
            if let Some(meta) = read_first_json_line(file.fd.as_raw_fd()) {
                if meta.get("type").and_then(|v| v.as_str()) == Some("session_meta") {
                    if let Some(payload) = meta.get("payload").and_then(|v| v.as_object()) {
                        let cid = payload
                            .get("id")
                            .and_then(|v| v.as_str())
                            .filter(|s| !s.is_empty())
                            .unwrap_or(&cand_id)
                            .to_string();
                        let ok = if id.is_empty() {
                            let pcwd = payload
                                .get("cwd")
                                .and_then(|v| v.as_str())
                                .unwrap_or("");
                            workspace_path(pcwd) == cwd
                        } else {
                            cid == id
                        };
                        if ok {
                            if let Some(origin) = origin.filter(|_| id.is_empty()) {
                                if origin.owned.contains(&cid) || !single_name(&cid) {
                                    continue;
                                }
                                let timestamp = payload
                                    .get("timestamp")
                                    .and_then(utc_millis)
                                    .or_else(|| meta.get("timestamp").and_then(utc_millis));
                                if let Some(ts) = timestamp {
                                    if !origin.matches(ts) {
                                        continue;
                                    }
                                    // Never resolve an ambiguous process or multiple matching files by mtime.
                                    if matched_start.timestamp_ms.is_some()
                                        || origin
                                            .competing
                                            .iter()
                                            .any(|&start| in_launch_window(start, ts))
                                    {
                                        return TranscriptMatch::default();
                                    }
                                    matched_start = TranscriptMatch {
                                        path: TranscriptPath {
                                            path: real.to_string_lossy().into_owned(),
                                            harness: h.to_string(),
                                            external_session_id: cid,
                                        },
                                        timestamp_ms: Some(ts),
                                    };
                                    continue;
                                }
                            }
                            matched = cid;
                        }
                    }
                }
            }
            if matched.is_empty() {
                continue;
            }
            cand_id = matched;
        }
        let path = TranscriptPath {
            path: real.to_string_lossy().into_owned(),
            harness: h.to_string(),
            external_session_id: cand_id,
        };
        if origin.is_none() {
            return TranscriptMatch {
                path,
                timestamp_ms: None,
            };
        }
        // Legacy rollouts can lack timestamps. A single candidate can
        // serve as a fallback, but mtime cannot distinguish two of them.
        multiple_legacy |= fallback.is_some();
        fallback.get_or_insert(path);
    }
    if matched_start.timestamp_ms.is_some() {
        matched_start
    } else if multiple_legacy {
        TranscriptMatch::default()
    } else {
        TranscriptMatch {
            path: fallback.unwrap_or_default(),
            timestamp_ms: None,
        }
    }
}

// ---------- Linux inotify TranscriptWatcher ----------

struct Subscription {
    client_path: String,
    offset: u64,
    max_bytes: u32,
    has_identity: bool,
    dev: u64,
    ino: u64,
    last_size: u64,
    saw_missing: bool,
    recent_only: bool,
    skipping_fragment: bool,
}

struct DirWatch {
    wd: i32,
    refs: usize,
}

pub struct TranscriptWatcher {
    inotify_fd: Option<OwnedFd>,
    path_subs: BTreeMap<String, BTreeMap<u64, Subscription>>,
    client_paths: BTreeMap<u64, BTreeSet<String>>,
    dir_watches: BTreeMap<String, DirWatch>,
    wd_to_dirs: BTreeMap<i32, BTreeSet<String>>,
    pending_dirty: BTreeSet<String>,
    round_robin_cursor: String,
}

pub const WATCHER_UNAVAILABLE: &str = "Chat watcher unavailable";
pub const WATCHER_CAPACITY: &str =
    "Chat watcher unavailable: check the host's inotify instance and file descriptor limits";
pub const WATCH_LIMIT: &str = "Chat watcher unavailable: check the host's inotify watch limit";

fn open_inotify() -> Result<OwnedFd, Problem> {
    let fd = unsafe { libc::inotify_init1(libc::IN_CLOEXEC | libc::IN_NONBLOCK) };
    if fd < 0 {
        let err = io::Error::last_os_error();
        return Err(Problem::io(match err.raw_os_error() {
            Some(libc::EMFILE | libc::ENFILE) => WATCHER_CAPACITY,
            _ => WATCHER_UNAVAILABLE,
        }));
    }
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
}

fn watch_error() -> Problem {
    Problem::io(
        if io::Error::last_os_error().raw_os_error() == Some(libc::ENOSPC) {
            WATCH_LIMIT
        } else {
            "cannot watch transcript directory"
        },
    )
}

impl TranscriptWatcher {
    pub fn new() -> Self {
        let inotify_fd = open_inotify()
            .map_err(|e| {
                eprintln!("side2d: {}. Retrying on the next subscription.", e.message);
            })
            .ok();
        Self {
            inotify_fd,
            path_subs: BTreeMap::new(),
            client_paths: BTreeMap::new(),
            dir_watches: BTreeMap::new(),
            wd_to_dirs: BTreeMap::new(),
            pending_dirty: BTreeSet::new(),
            round_robin_cursor: String::new(),
        }
    }

    /// Retry after startup resource pressure. Only publish the descriptor
    /// once the event loop is listening, so a failed registration can retry.
    pub fn ensure_registered(
        &mut self,
        register: impl FnOnce(RawFd) -> Result<(), Problem>,
    ) -> Result<(), Problem> {
        if self.inotify_fd.is_none() {
            let fd = open_inotify()?;
            register(fd.as_raw_fd())?;
            self.inotify_fd = Some(fd);
        }
        Ok(())
    }

    pub fn raw_fd(&self) -> Option<RawFd> {
        self.inotify_fd.as_ref().map(|f| f.as_raw_fd())
    }

    pub fn empty(&self) -> bool {
        self.path_subs.is_empty()
    }

    pub fn has_pending_work(&self) -> bool {
        !self.pending_dirty.is_empty()
    }

    fn acquire_dir_watch(&mut self, dir: &str) -> Result<(), Problem> {
        let ifd = self
            .raw_fd()
            .ok_or_else(|| Problem::io(WATCHER_UNAVAILABLE))?;
        let cdir = CString::new(dir).map_err(|_| Problem::invalid("invalid dir path"))?;
        if let Some(dw) = self.dir_watches.get_mut(dir) {
            if dw.wd < 0 {
                let wd = unsafe { libc::inotify_add_watch(ifd, cdir.as_ptr(), WATCH_MASK) };
                if wd < 0 {
                    return Err(watch_error());
                }
                dw.wd = wd;
                self.wd_to_dirs
                    .entry(wd)
                    .or_default()
                    .insert(dir.to_string());
            }
            dw.refs += 1;
            return Ok(());
        }
        let wd = unsafe { libc::inotify_add_watch(ifd, cdir.as_ptr(), WATCH_MASK) };
        if wd < 0 {
            return Err(watch_error());
        }
        self.dir_watches
            .insert(dir.to_string(), DirWatch { wd, refs: 1 });
        self.wd_to_dirs
            .entry(wd)
            .or_default()
            .insert(dir.to_string());
        Ok(())
    }

    fn release_dir_watch(&mut self, dir: &str) {
        let Some(dw) = self.dir_watches.get_mut(dir) else {
            return;
        };
        if dw.refs > 1 {
            dw.refs -= 1;
            return;
        }
        let wd = dw.wd;
        self.dir_watches.remove(dir);
        if let Some(set) = self.wd_to_dirs.get_mut(&wd) {
            set.remove(dir);
            if set.is_empty() {
                self.wd_to_dirs.remove(&wd);
                if let Some(ifd) = self.raw_fd() {
                    if wd >= 0 {
                        unsafe {
                            libc::inotify_rm_watch(ifd, wd);
                        }
                    }
                }
            }
        }
    }

    fn mark_dir_paths_dirty(&mut self, dir: &str, mark_replaced: bool) {
        for (canonical, subs) in &mut self.path_subs {
            if Path::new(canonical)
                .parent()
                .map(|p| p.to_string_lossy() == dir)
                .unwrap_or(false)
            {
                self.pending_dirty.insert(canonical.clone());
                if mark_replaced {
                    for sub in subs.values_mut() {
                        if sub.has_identity {
                            sub.saw_missing = true;
                        }
                    }
                }
            }
        }
    }

    fn try_reacquire_dir_watches(&mut self) {
        let Some(ifd) = self.raw_fd() else {
            return;
        };
        let dirs_to_retry: Vec<String> = self
            .dir_watches
            .iter()
            .filter(|(_, dw)| dw.wd < 0)
            .map(|(d, _)| d.clone())
            .collect();
        for dir in dirs_to_retry {
            let Ok(cdir) = CString::new(dir.as_str()) else {
                continue;
            };
            let wd = unsafe { libc::inotify_add_watch(ifd, cdir.as_ptr(), WATCH_MASK) };
            if wd >= 0 {
                if let Some(dw) = self.dir_watches.get_mut(&dir) {
                    dw.wd = wd;
                }
                self.wd_to_dirs.entry(wd).or_default().insert(dir.clone());
                self.mark_dir_paths_dirty(&dir, false);
            }
        }
    }

    fn remove_subscription(&mut self, client_cookie: u64, canonical_path: &str) {
        if let Some(set) = self.client_paths.get_mut(&client_cookie) {
            set.remove(canonical_path);
            if set.is_empty() {
                self.client_paths.remove(&client_cookie);
            }
        }
        let empty = if let Some(subs) = self.path_subs.get_mut(canonical_path) {
            subs.remove(&client_cookie);
            subs.is_empty()
        } else {
            false
        };
        if empty {
            self.pending_dirty.remove(canonical_path);
            self.path_subs.remove(canonical_path);
            if let Some(parent) = Path::new(canonical_path).parent() {
                self.release_dir_watch(&parent.to_string_lossy());
            }
        }
    }

    pub fn watch(
        &mut self,
        client_cookie: u64,
        path: &str,
        offset: u64,
        max_bytes: u32,
    ) -> Result<TranscriptUpdate, Problem> {
        if self.inotify_fd.is_none() {
            return Err(Problem::io(WATCHER_UNAVAILABLE));
        }
        let (home, real) = canonicalize_transcript_path(path)?;
        let canonical = real.to_string_lossy().into_owned();
        let limit = max_bytes.clamp(MIN_CHUNK_BYTES, MAX_CHUNK_BYTES);

        if let Some(set) = self.client_paths.get(&client_cookie) {
            if !set.contains(&canonical) && set.len() >= MAX_WATCHES_PER_CLIENT {
                return Err(Problem::limit("too many watched transcripts"));
            }
        }

        let parent = real
            .parent()
            .ok_or_else(|| Problem::invalid("invalid transcript path"))?;
        let _ = open_dir_pinned(&home, parent)?;

        let dir_str = parent.to_string_lossy().into_owned();
        let path_is_new = !self.path_subs.contains_key(&canonical);
        if path_is_new {
            self.acquire_dir_watch(&dir_str)?;
        } else {
            self.try_reacquire_dir_watches();
        }

        let recent_only = offset == RECENT_OFFSET;
        let mut sub = Subscription {
            client_path: path.to_string(),
            offset: 0,
            max_bytes: limit,
            has_identity: false,
            dev: 0,
            ino: 0,
            last_size: 0,
            saw_missing: false,
            recent_only,
            skipping_fragment: false,
        };

        let initial = match open_transcript_pinned(&home, &real) {
            Ok(file) => {
                let file_size = file.info.st_size.max(0) as u64;
                let upd = read_incremental(
                    file.fd.as_raw_fd(),
                    file_size,
                    offset,
                    limit,
                    path,
                    false,
                    if recent_only { limit } else { 0 },
                    &mut sub.skipping_fragment,
                )?;
                sub.offset = upd.next_offset;
                sub.has_identity = true;
                sub.dev = file.info.st_dev as u64;
                sub.ino = file.info.st_ino as u64;
                sub.last_size = file_size;
                sub.saw_missing = false;
                upd
            }
            Err(e) if e.code == ErrorCode::Missing => TranscriptUpdate {
                path: path.to_string(),
                data: WireBytes(Vec::new()),
                next_offset: 0,
                file_size: 0,
                truncated: !recent_only && offset > 0,
            },
            Err(e) => {
                if path_is_new {
                    self.release_dir_watch(&dir_str);
                }
                return Err(e);
            }
        };

        let mut needs_reconcile = initial.next_offset < initial.file_size;
        if !needs_reconcile {
            if let Ok(check) = open_transcript_pinned(&home, &real) {
                let now_size = check.info.st_size.max(0) as u64;
                if !sub.has_identity
                    || (check.info.st_dev as u64) != sub.dev
                    || (check.info.st_ino as u64) != sub.ino
                    || now_size != sub.last_size
                    || now_size > sub.offset
                {
                    needs_reconcile = true;
                }
            }
        }

        self.client_paths
            .entry(client_cookie)
            .or_default()
            .insert(canonical.clone());
        self.path_subs
            .entry(canonical.clone())
            .or_default()
            .insert(client_cookie, sub);
        if needs_reconcile {
            self.pending_dirty.insert(canonical);
        }
        Ok(initial)
    }

    pub fn unwatch(&mut self, client_cookie: u64, path: &str) {
        let Some(cpaths) = self.client_paths.get(&client_cookie) else {
            return;
        };
        if let Ok((_, real)) = canonicalize_transcript_path(path) {
            let canon = real.to_string_lossy().into_owned();
            if cpaths.contains(&canon) {
                self.remove_subscription(client_cookie, &canon);
                return;
            }
        }
        let matched: Vec<String> = cpaths
            .iter()
            .filter(|canon| {
                canon.as_str() == path
                    || self
                        .path_subs
                        .get(*canon)
                        .and_then(|m| m.get(&client_cookie))
                        .is_some_and(|s| s.client_path == path)
            })
            .cloned()
            .collect();
        for canon in matched {
            self.remove_subscription(client_cookie, &canon);
        }
    }

    pub fn remove_client(&mut self, client_cookie: u64) {
        let paths: Vec<String> = self
            .client_paths
            .get(&client_cookie)
            .map(|s| s.iter().cloned().collect())
            .unwrap_or_default();
        for p in paths {
            self.remove_subscription(client_cookie, &p);
        }
    }

    fn poll_inotify_events(&mut self) {
        let Some(ifd) = self.raw_fd() else {
            return;
        };
        let mut overflow = false;
        let mut need_reacquire = false;
        let ev_size = std::mem::size_of::<libc::inotify_event>();
        let mut buf = [0u8; 16384];

        for _ in 0..64 {
            let n = unsafe {
                libc::read(ifd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len())
            };
            if n < 0 {
                if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                break;
            }
            if n == 0 {
                break;
            }
            let n = n as usize;
            let mut off = 0usize;
            while off + ev_size <= n {
                let ev: libc::inotify_event = unsafe {
                    std::ptr::read_unaligned(buf.as_ptr().add(off).cast::<libc::inotify_event>())
                };
                let step = ev_size + ev.len as usize;
                if off + step > n {
                    break;
                }
                let name_bytes = &buf[off + ev_size..off + step];
                off += step;

                if (ev.mask & libc::IN_Q_OVERFLOW) != 0 {
                    overflow = true;
                    continue;
                }
                if (ev.mask & (libc::IN_IGNORED | libc::IN_DELETE_SELF | libc::IN_MOVE_SELF)) != 0 {
                    if let Some(dirs) = self.wd_to_dirs.remove(&ev.wd) {
                        for dir in dirs {
                            if let Some(dw) = self.dir_watches.get_mut(&dir) {
                                if dw.wd == ev.wd {
                                    dw.wd = -1;
                                    need_reacquire = true;
                                }
                            }
                            self.mark_dir_paths_dirty(&dir, true);
                        }
                        if (ev.mask & libc::IN_IGNORED) == 0 && ev.wd >= 0 {
                            unsafe {
                                libc::inotify_rm_watch(ifd, ev.wd);
                            }
                        }
                    }
                    continue;
                }
                if ev.len == 0 {
                    continue;
                }
                let nul_pos = name_bytes
                    .iter()
                    .position(|&b| b == 0)
                    .unwrap_or(name_bytes.len());
                if nul_pos == 0 {
                    continue;
                }
                let Ok(name) = std::str::from_utf8(&name_bytes[..nul_pos]) else {
                    continue;
                };
                let unlinked = (ev.mask & (libc::IN_DELETE | libc::IN_MOVED_FROM)) != 0;
                if let Some(dirs) = self.wd_to_dirs.get(&ev.wd).cloned() {
                    for dir in dirs {
                        let candidate = Path::new(&dir).join(name).to_string_lossy().into_owned();
                        if let Some(subs) = self.path_subs.get_mut(&candidate) {
                            // Atomic snapshots can replace each other twice
                            // before drain and reuse the original inode.
                            if unlinked
                                || (ev.mask & libc::IN_MOVED_TO != 0
                                    && Path::new(&dir).ends_with("side2-nanocoder"))
                            {
                                for sub in subs.values_mut() {
                                    if sub.has_identity {
                                        sub.saw_missing = true;
                                    }
                                }
                            }
                            self.pending_dirty.insert(candidate);
                        }
                    }
                }
            }
        }

        if overflow {
            for canonical in self.path_subs.keys() {
                self.pending_dirty.insert(canonical.clone());
            }
        }
        if need_reacquire || self.dir_watches.values().any(|dw| dw.wd < 0) {
            self.try_reacquire_dir_watches();
        }
    }

    pub fn drain(&mut self) -> Vec<(u64, TranscriptUpdate)> {
        self.drain_budgeted(DEFAULT_TICK_BUDGET_BYTES)
    }

    pub fn drain_budgeted(&mut self, tick_budget_bytes: u64) -> Vec<(u64, TranscriptUpdate)> {
        self.poll_inotify_events();
        self.drain_pending(tick_budget_bytes)
    }

    pub fn drain_pending(&mut self, tick_budget_bytes: u64) -> Vec<(u64, TranscriptUpdate)> {
        let mut out = Vec::new();
        if self.pending_dirty.is_empty() {
            return out;
        }
        let Ok(home) = daemon_home() else {
            return out;
        };

        let ordered: Vec<String> = if self.round_robin_cursor.is_empty() {
            self.pending_dirty.iter().cloned().collect()
        } else {
            let mut v = Vec::with_capacity(self.pending_dirty.len());
            for s in self.pending_dirty.iter() {
                if s > &self.round_robin_cursor {
                    v.push(s.clone());
                }
            }
            for s in self.pending_dirty.iter() {
                if s <= &self.round_robin_cursor {
                    v.push(s.clone());
                }
            }
            v
        };

        struct Frontier {
            canonical: String,
            file: OpenedTranscript,
            size: u64,
            active: bool,
        }
        let mut frontiers = Vec::with_capacity(ordered.len());
        for canonical in ordered {
            let empty = self
                .path_subs
                .get(&canonical)
                .map(|m| m.is_empty())
                .unwrap_or(true);
            if empty {
                self.pending_dirty.remove(&canonical);
                continue;
            }
            let path = Path::new(&canonical);
            let root = if path
                .parent()
                .is_some_and(|dir| dir.ends_with("side2-nanocoder"))
            {
                // Recheck the allowlist on every atomic replacement even
                // when XDG_RUNTIME_DIR happens to be under HOME.
                let Ok((root, checked)) = canonicalize_transcript_path(&canonical) else {
                    self.pending_dirty.remove(&canonical);
                    continue;
                };
                if checked != path {
                    self.pending_dirty.remove(&canonical);
                    continue;
                }
                Some(root)
            } else {
                None
            };
            match open_transcript_pinned(root.as_deref().unwrap_or(&home), path) {
                Ok(file) => {
                    let size = file.info.st_size.max(0) as u64;
                    frontiers.push(Frontier {
                        canonical,
                        file,
                        size,
                        active: true,
                    });
                }
                Err(e) => {
                    if e.code == ErrorCode::Missing {
                        if let Some(subs) = self.path_subs.get_mut(&canonical) {
                            for sub in subs.values_mut() {
                                if sub.has_identity {
                                    sub.saw_missing = true;
                                }
                            }
                        }
                    }
                    self.pending_dirty.remove(&canonical);
                }
            }
        }

        let mut budget_used = 0u64;
        let mut budget_exhausted = false;
        for _ in 0..4096 {
            if budget_exhausted {
                break;
            }
            let mut any_active = false;
            let mut made_progress = false;

            for f in &mut frontiers {
                if !f.active {
                    continue;
                }
                let Some(subs) = self.path_subs.get_mut(&f.canonical) else {
                    f.active = false;
                    self.pending_dirty.remove(&f.canonical);
                    continue;
                };
                if subs.is_empty() {
                    f.active = false;
                    self.pending_dirty.remove(&f.canonical);
                    continue;
                }

                let mut path_needs_more = false;
                for (&cookie, sub) in subs.iter_mut() {
                    let replaced = sub.has_identity
                        && (sub.saw_missing
                            || sub.dev != f.file.info.st_dev as u64
                            || sub.ino != f.file.info.st_ino as u64);
                    let shrank = f.size < sub.offset;
                    let force_reset = replaced
                        || shrank
                        || (!sub.has_identity
                            && sub.recent_only
                            && f.size > sub.max_bytes as u64);
                    let needs_read = force_reset || sub.offset < f.size;
                    if !needs_read {
                        sub.has_identity = true;
                        sub.dev = f.file.info.st_dev as u64;
                        sub.ino = f.file.info.st_ino as u64;
                        sub.last_size = f.size;
                        sub.saw_missing = false;
                        continue;
                    }
                    if tick_budget_bytes > 0 && budget_used >= tick_budget_bytes {
                        path_needs_more = true;
                        budget_exhausted = true;
                        break;
                    }
                    let mut step_limit = sub.max_bytes;
                    if tick_budget_bytes > 0 {
                        let rem = tick_budget_bytes - budget_used;
                        if budget_used > 0 && rem < MIN_CHUNK_BYTES as u64 && !force_reset {
                            path_needs_more = true;
                            budget_exhausted = true;
                            break;
                        }
                        if rem < step_limit as u64 {
                            step_limit = (rem as u32).max(MIN_CHUNK_BYTES);
                        }
                    }
                    if let Ok(upd) = read_incremental(
                        f.file.fd.as_raw_fd(),
                        f.size,
                        sub.offset,
                        step_limit,
                        &sub.client_path,
                        force_reset,
                        if sub.recent_only { sub.max_bytes } else { 0 },
                        &mut sub.skipping_fragment,
                    ) {
                        let bytes_read = if upd.truncated {
                            (step_limit as u64).min(f.size)
                        } else {
                            upd.next_offset.saturating_sub(sub.offset)
                        };
                        sub.has_identity = true;
                        sub.dev = f.file.info.st_dev as u64;
                        sub.ino = f.file.info.st_ino as u64;
                        sub.last_size = f.size;
                        sub.saw_missing = false;
                        sub.offset = upd.next_offset;
                        budget_used += bytes_read;
                        if !upd.data.0.is_empty() || upd.truncated {
                            out.push((cookie, upd));
                            made_progress = true;
                        }
                        if sub.offset < f.size && bytes_read > 0 {
                            path_needs_more = true;
                        }
                    }
                }
                if !path_needs_more {
                    f.active = false;
                    self.pending_dirty.remove(&f.canonical);
                } else {
                    any_active = true;
                }
                if budget_exhausted {
                    break;
                }
                self.round_robin_cursor = f.canonical.clone();
            }
            if !any_active || !made_progress {
                break;
            }
        }
        out
    }
}

impl Default for TranscriptWatcher {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod recovery_tests {
    use super::*;

    #[test]
    fn watcher_recovers_without_leaking_or_double_registering() {
        let mut w = TranscriptWatcher::new();
        w.inotify_fd.take();
        assert!(w
            .ensure_registered(|_| Err(Problem::io("poll failure")))
            .is_err());
        assert!(w.raw_fd().is_none());
        let mut registered = None;
        w.ensure_registered(|fd| {
            registered = Some(fd);
            Ok(())
        })
        .unwrap();
        assert!(registered.is_some());
        assert_eq!(w.raw_fd(), registered);
        w.ensure_registered(|_| panic!("registered twice")).unwrap();
    }
}
