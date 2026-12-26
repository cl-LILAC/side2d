//! Filesystem, socket path, directory locking, atomic writes, and `/proc/self/exe` helpers
//! matching C++ `shared/io.cpp` and `daemon/self_exe.hpp`.

use std::ffi::CString;
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::os::fd::{FromRawFd, OwnedFd};
use std::os::unix::fs::{MetadataExt, OpenOptionsExt, PermissionsExt};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};

use side2_proto::Problem;

static TMP_SEQ: AtomicU64 = AtomicU64::new(1);

pub fn default_socket_for(
    side2_socket: Option<&str>,
    xdg_runtime_dir: Option<&str>,
    run_user_dir: &Path,
    uid: u32,
) -> PathBuf {
    if let Some(s) = side2_socket.filter(|s| !s.is_empty()) {
        return PathBuf::from(s);
    }
    if let Some(d) = xdg_runtime_dir.filter(|s| !s.is_empty()) {
        return PathBuf::from(d).join("side2/side2d.sock");
    }
    if let Ok(meta) = fs::symlink_metadata(run_user_dir) {
        if meta.file_type().is_dir() && meta.uid() == uid && (meta.permissions().mode() & 0o077) == 0 {
            return run_user_dir.join("side2/side2d.sock");
        }
    }
    PathBuf::from("/tmp/side2/side2d.sock")
}

pub fn default_socket() -> PathBuf {
    let uid = unsafe { libc::geteuid() };
    let s2 = std::env::var("SIDE2_SOCKET").ok();
    let xdg = std::env::var("XDG_RUNTIME_DIR").ok();
    default_socket_for(
        s2.as_deref(),
        xdg.as_deref(),
        &PathBuf::from(format!("/run/user/{uid}")),
        uid,
    )
}

pub fn default_state() -> PathBuf {
    let base = std::env::var("XDG_STATE_HOME")
        .ok()
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| {
            let home = std::env::var("HOME").unwrap_or_default();
            format!("{home}/.local/state")
        });
    PathBuf::from(base).join("side2")
}

pub fn private_directory(path: &Path) -> Result<(), Problem> {
    if let Some(parent) = path.parent() {
        if !parent.as_os_str().is_empty() {
            fs::create_dir_all(parent)
                .map_err(|e| Problem::io(format!("create_dir_all {}: {e}", parent.display())))?;
        }
    }
    match fs::create_dir(path) {
        Ok(()) => {
            fs::set_permissions(path, fs::Permissions::from_mode(0o700))
                .map_err(|e| Problem::io(format!("chmod 0700 {}: {e}", path.display())))?;
        }
        Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => {}
        Err(e) => return Err(Problem::io(format!("mkdir {}: {e}", path.display()))),
    }
    let meta = fs::symlink_metadata(path)
        .map_err(|e| Problem::io(format!("lstat {}: {e}", path.display())))?;
    let uid = unsafe { libc::geteuid() };
    if !meta.file_type().is_dir() || meta.uid() != uid || (meta.permissions().mode() & 0o077) != 0 {
        return Err(Problem::invalid(format!(
            "expected private, user-owned directory: {}",
            path.display()
        )));
    }
    Ok(())
}

pub fn lock_file(path: &Path) -> Result<OwnedFd, Problem> {
    let cpath = CString::new(path.as_os_str().as_encoded_bytes())
        .map_err(|_| Problem::invalid("invalid lock path"))?;
    let fd = unsafe {
        libc::open(
            cpath.as_ptr(),
            libc::O_CREAT | libc::O_RDWR | libc::O_CLOEXEC | libc::O_NOFOLLOW,
            0o600,
        )
    };
    if fd < 0 {
        return Err(Problem::io(format!(
            "open lock {}: {}",
            path.display(),
            std::io::Error::last_os_error()
        )));
    }
    let owned = unsafe { OwnedFd::from_raw_fd(fd) };
    let rc = unsafe { libc::flock(fd, libc::LOCK_EX | libc::LOCK_NB) };
    if rc != 0 {
        return Err(Problem::io(format!(
            "directory already in use ({}): {}",
            path.display(),
            std::io::Error::last_os_error()
        )));
    }
    Ok(owned)
}

pub fn default_config_dir() -> PathBuf {
    let base = std::env::var("XDG_CONFIG_HOME")
        .ok()
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| {
            let home = std::env::var("HOME").unwrap_or_default();
            format!("{home}/.config")
        });
    PathBuf::from(base).join("side2")
}

pub fn write_file_atomic_mode(path: &Path, bytes: &[u8], mode: u32) -> Result<(), Problem> {
    write_file_atomic(path, bytes, mode, true)
}

/// Replace a file in one step without waiting for it to reach the disk. A
/// crash can leave it empty or short, so use this only for a copy that a
/// reader checks and can do without.
pub fn replace_file_unsynced(path: &Path, bytes: &[u8]) -> Result<(), Problem> {
    write_file_atomic(path, bytes, 0o600, false)
}

fn write_file_atomic(path: &Path, bytes: &[u8], mode: u32, sync: bool) -> Result<(), Problem> {
    if let Some(parent) = path.parent() {
        if !parent.as_os_str().is_empty() {
            fs::create_dir_all(parent)
                .map_err(|e| Problem::io(format!("create_dir_all {}: {e}", parent.display())))?;
        }
    }
    let seq = TMP_SEQ.fetch_add(1, Ordering::Relaxed);
    let tmp = PathBuf::from(format!(
        "{}.tmp.{}.{}",
        path.display(),
        std::process::id(),
        seq
    ));
    let mut f = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(mode)
        .open(&tmp)
        .map_err(|e| Problem::io(format!("open temp {}: {e}", tmp.display())))?;
    let _ = f.set_permissions(fs::Permissions::from_mode(mode));
    if let Err(e) = f
        .write_all(bytes)
        .and_then(|_| if sync { f.sync_all() } else { Ok(()) })
    {
        let _ = fs::remove_file(&tmp);
        return Err(Problem::io(format!("write temp {}: {e}", tmp.display())));
    }
    drop(f);
    if let Err(e) = fs::rename(&tmp, path) {
        let _ = fs::remove_file(&tmp);
        return Err(Problem::io(format!("rename {}: {e}", path.display())));
    }
    Ok(())
}

pub fn atomic_file(path: &Path, bytes: &[u8]) -> Result<(), Problem> {
    write_file_atomic_mode(path, bytes, 0o600)
}

pub fn resolve_self_exe(link: String) -> PathBuf {
    const DELETED: &str = " (deleted)";
    if let Some(clean) = link.strip_suffix(DELETED) {
        if !clean.is_empty() {
            if let Ok(c) = CString::new(clean) {
                if unsafe { libc::access(c.as_ptr(), libc::X_OK) } == 0 {
                    return PathBuf::from(clean);
                }
            }
        }
        return PathBuf::from("/proc/self/exe");
    }
    if link.is_empty() {
        PathBuf::from("/proc/self/exe")
    } else {
        PathBuf::from(link)
    }
}

pub fn self_exe_path() -> PathBuf {
    match fs::read_link("/proc/self/exe") {
        Ok(p) => resolve_self_exe(p.to_string_lossy().into_owned()),
        Err(_) => PathBuf::from("/proc/self/exe"),
    }
}
