//! Config file sync store (`~/.config/side2/{keybinds.lua,preferences.lua,fleet.lua,themes/*.lua}`).
//! Exact port of `daemon/config_store.cpp`.

use std::ffi::CString;
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::path::PathBuf;

use rand::RngCore;
use sha2::{Digest, Sha256};
use side2_proto::{
    ConfigFileData, ConfigFileMeta, ConfigFilePut, ConfigManifest, ErrorCode, Problem,
    WireBytes,
};

const CONFIG_FILE_LIMIT: usize = 256 * 1024;
const CONFIG_NAMES: [&str; 3] = ["keybinds.lua", "preferences.lua", "fleet.lua"];

pub fn sha256_hex(bytes: &[u8]) -> String {
    let digest = Sha256::digest(bytes);
    let mut hex = String::with_capacity(64);
    const HEX: &[u8; 16] = b"0123456789abcdef";
    for b in digest {
        hex.push(HEX[(b >> 4) as usize] as char);
        hex.push(HEX[(b & 0xf) as usize] as char);
    }
    hex
}

pub fn allowed_config_path(path: &str) -> bool {
    if path.contains('\0') {
        return false;
    }
    if CONFIG_NAMES.contains(&path) {
        return true;
    }
    let Some(rest) = path.strip_prefix("themes/") else {
        return false;
    };
    if !rest.ends_with(".lua") || path.contains("..") {
        return false;
    }
    let stem = &rest[..rest.len() - 4];
    if stem.is_empty() || stem.starts_with('.') {
        return false;
    }
    stem.bytes()
        .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b'-'))
}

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

fn file_mtime_ms(st: &libc::stat) -> u64 {
    if st.st_mtime < 0 {
        0
    } else {
        (st.st_mtime as u64)
            .saturating_mul(1000)
            .saturating_add((st.st_mtime_nsec.max(0) as u64) / 1_000_000)
    }
}

fn config_error(action: &str, err: io::Error) -> Problem {
    let raw = err.raw_os_error().unwrap_or(0);
    let code = if raw == libc::ENOENT {
        ErrorCode::Missing
    } else if raw == libc::ELOOP
        || raw == libc::ENOTDIR
        || raw == libc::ENAMETOOLONG
        || raw == libc::ENXIO
    {
        ErrorCode::Invalid
    } else {
        ErrorCode::Io
    };
    Problem::new(code, format!("{action}: {err}"))
}

fn config_directory(parent: RawFd, name: &str, create: bool) -> Result<OwnedFd, Problem> {
    let cname = CString::new(name).map_err(|_| Problem::invalid("invalid config dir name"))?;
    if create {
        let rc = unsafe { libc::mkdirat(parent, cname.as_ptr(), 0o700) };
        if rc < 0 {
            let err = io::Error::last_os_error();
            if err.raw_os_error() != Some(libc::EEXIST) {
                return Err(config_error("create config directory", err));
            }
        }
    }
    let fd = unsafe {
        libc::openat(
            parent,
            cname.as_ptr(),
            libc::O_RDONLY | libc::O_DIRECTORY | libc::O_CLOEXEC | libc::O_NOFOLLOW,
        )
    };
    if fd < 0 {
        return Err(config_error(
            "open config directory",
            io::Error::last_os_error(),
        ));
    }
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
}

fn config_root(create: bool) -> Result<OwnedFd, Problem> {
    let base = match std::env::var("XDG_CONFIG_HOME") {
        Ok(xdg) if PathBuf::from(&xdg).is_absolute() => PathBuf::from(xdg),
        _ => daemon_home()?.join(".config"),
    };
    if create {
        fs::create_dir_all(&base).map_err(|e| config_error("create config home", e))?;
    }
    let cbase = CString::new(base.as_os_str().as_encoded_bytes())
        .map_err(|_| Problem::invalid("invalid config home"))?;
    let pfd = unsafe {
        libc::open(
            cbase.as_ptr(),
            libc::O_RDONLY | libc::O_DIRECTORY | libc::O_CLOEXEC,
        )
    };
    if pfd < 0 {
        return Err(config_error("open config home", io::Error::last_os_error()));
    }
    let parent = unsafe { OwnedFd::from_raw_fd(pfd) };
    config_directory(parent.as_raw_fd(), "side2", create)
}

fn config_target(path: &str, put_size: Option<usize>) -> Result<(OwnedFd, String), Problem> {
    if !allowed_config_path(path) {
        return Err(Problem::invalid("path outside config sync allowlist"));
    }
    if let Some(sz) = put_size {
        if sz > CONFIG_FILE_LIMIT {
            return Err(Problem::limit("config file exceeds 256 KiB"));
        }
    }
    let create = put_size.is_some();
    let dir = config_root(create)?;
    if let Some(rest) = path.strip_prefix("themes/") {
        let themes = config_directory(dir.as_raw_fd(), "themes", create)?;
        Ok((themes, rest.to_string()))
    } else {
        Ok((dir, path.to_string()))
    }
}

fn read_config_from_dir(dir: RawFd, name: &str, relpath: &str) -> Result<ConfigFileData, Problem> {
    let cname = CString::new(name).map_err(|_| Problem::invalid("invalid config filename"))?;
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::fstatat(dir, cname.as_ptr(), &mut st, libc::AT_SYMLINK_NOFOLLOW) } < 0 {
        return Err(config_error("stat config path", io::Error::last_os_error()));
    }
    if (st.st_mode & libc::S_IFMT) != libc::S_IFREG {
        return Err(Problem::invalid("expected regular config file"));
    }
    let fd = unsafe {
        libc::openat(
            dir,
            cname.as_ptr(),
            libc::O_RDONLY | libc::O_NONBLOCK | libc::O_NOCTTY | libc::O_CLOEXEC | libc::O_NOFOLLOW,
        )
    };
    if fd < 0 {
        return Err(config_error("open config file", io::Error::last_os_error()));
    }
    let file = unsafe { OwnedFd::from_raw_fd(fd) };
    if unsafe { libc::fstat(file.as_raw_fd(), &mut st) } < 0 {
        return Err(config_error("stat config file", io::Error::last_os_error()));
    }
    if (st.st_mode & libc::S_IFMT) != libc::S_IFREG {
        return Err(Problem::invalid("expected regular config file"));
    }
    if st.st_size < 0 || (st.st_size as usize) > CONFIG_FILE_LIMIT {
        return Err(Problem::limit("config file exceeds 256 KiB"));
    }
    let mut content = Vec::with_capacity(st.st_size as usize);
    let mut buf = [0u8; 8192];
    loop {
        let n = unsafe {
            libc::read(
                file.as_raw_fd(),
                buf.as_mut_ptr().cast::<libc::c_void>(),
                buf.len(),
            )
        };
        if n < 0 {
            let err = io::Error::last_os_error();
            if err.raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            return Err(config_error("read config file", err));
        }
        if n == 0 {
            break;
        }
        if content.len() + (n as usize) > CONFIG_FILE_LIMIT {
            return Err(Problem::limit("config file exceeds 256 KiB"));
        }
        content.extend_from_slice(&buf[..n as usize]);
    }
    let mut final_st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::fstat(file.as_raw_fd(), &mut final_st) } < 0 {
        return Err(config_error("stat config file", io::Error::last_os_error()));
    }
    if content.len() as i64 != st.st_size
        || st.st_mtime != final_st.st_mtime
        || st.st_mtime_nsec != final_st.st_mtime_nsec
    {
        return Err(Problem::io("config file changed during read"));
    }
    let sha = sha256_hex(&content);
    Ok(ConfigFileData {
        relpath: relpath.to_string(),
        mtime_ms: file_mtime_ms(&st),
        sha256: sha,
        content: WireBytes(content),
    })
}

pub fn read_config_manifest() -> Result<ConfigManifest, Problem> {
    let mut out = ConfigManifest::default();
    let root = match config_root(false) {
        Ok(r) => r,
        Err(e) if e.code == ErrorCode::Missing => return Ok(out),
        Err(e) => return Err(e),
    };
    let mut collect = |dir: RawFd, name: &str, relpath: &str| -> Result<(), Problem> {
        match read_config_from_dir(dir, name, relpath) {
            Ok(file) => {
                out.files.push(ConfigFileMeta {
                    relpath: relpath.to_string(),
                    mtime_ms: file.mtime_ms,
                    sha256: file.sha256,
                    size: file.content.0.len() as u64,
                });
                Ok(())
            }
            Err(e)
                if matches!(
                    e.code,
                    ErrorCode::Missing | ErrorCode::Invalid | ErrorCode::Limit
                ) =>
            {
                Ok(())
            }
            Err(e) => Err(e),
        }
    };
    for name in CONFIG_NAMES {
        collect(root.as_raw_fd(), name, name)?;
    }
    match config_directory(root.as_raw_fd(), "themes", false) {
        Ok(themes) => {
            let raw = themes.as_raw_fd();
            // fdopendir takes ownership of the fd upon success.
            let dirp = unsafe { libc::fdopendir(raw) };
            if dirp.is_null() {
                return Err(config_error(
                    "list config themes",
                    io::Error::last_os_error(),
                ));
            }
            std::mem::forget(themes);
            let mut names = Vec::new();
            loop {
                unsafe {
                    let ent = libc::readdir(dirp);
                    if ent.is_null() {
                        break;
                    }
                    let cstr = std::ffi::CStr::from_ptr((*ent).d_name.as_ptr());
                    if let Ok(s) = cstr.to_str() {
                        names.push(s.to_string());
                    }
                }
            }
            let dir_fd = unsafe { libc::dirfd(dirp) };
            let mut res = Ok(());
            for name in &names {
                let rel = format!("themes/{name}");
                if allowed_config_path(&rel) {
                    if let Err(e) = collect(dir_fd, name, &rel) {
                        res = Err(e);
                        break;
                    }
                }
            }
            unsafe {
                libc::closedir(dirp);
            }
            res?;
        }
        Err(e) if matches!(e.code, ErrorCode::Missing | ErrorCode::Invalid) => {}
        Err(e) => return Err(e),
    }
    out.files.sort_by(|a, b| a.relpath.cmp(&b.relpath));
    Ok(out)
}

pub fn read_config_file(relpath: &str) -> Result<ConfigFileData, Problem> {
    let (dir, name) = config_target(relpath, None)?;
    read_config_from_dir(dir.as_raw_fd(), &name, relpath)
}

pub fn write_config_file(req: &ConfigFilePut) -> Result<bool, Problem> {
    let (dir, name) = config_target(&req.relpath, Some(req.content.0.len()))?;
    if unsafe { libc::flock(dir.as_raw_fd(), libc::LOCK_EX) } < 0 {
        return Err(config_error(
            "lock config directory",
            io::Error::last_os_error(),
        ));
    }
    let new_sha = sha256_hex(&req.content.0);
    match read_config_from_dir(dir.as_raw_fd(), &name, &req.relpath) {
        Ok(old) => {
            if old.sha256 == new_sha {
                return Ok(false);
            }
            if old.mtime_ms > req.mtime_ms
                || (old.mtime_ms == req.mtime_ms && old.sha256 > new_sha)
            {
                return Ok(false);
            }
        }
        Err(e) if e.code == ErrorCode::Missing => {}
        Err(e) => return Err(e),
    }

    let pid = unsafe { libc::getpid() };
    let mut tmp = format!("{name}.tmp.{pid}");
    if tmp.len() > 255 {
        tmp = format!(".side2.tmp.{pid}");
    }
    let open_tmp = |tname: &str| -> io::Result<OwnedFd> {
        let ct = CString::new(tname).unwrap();
        let fd = unsafe {
            libc::openat(
                dir.as_raw_fd(),
                ct.as_ptr(),
                libc::O_CREAT | libc::O_EXCL | libc::O_NOFOLLOW | libc::O_WRONLY | libc::O_CLOEXEC,
                0o600,
            )
        };
        if fd < 0 {
            Err(io::Error::last_os_error())
        } else {
            Ok(unsafe { OwnedFd::from_raw_fd(fd) })
        }
    };
    let file = match open_tmp(&tmp) {
        Ok(f) => f,
        Err(e) if e.raw_os_error() == Some(libc::EEXIST) => {
            let mut r = [0u8; 8];
            rand::rngs::OsRng.fill_bytes(&mut r);
            tmp = format!(".side2.tmp.{}", u64::from_ne_bytes(r));
            open_tmp(&tmp).map_err(|e2| config_error("create temporary config file", e2))?
        }
        Err(e) => return Err(config_error("create temporary config file", e)),
    };

    let ctmp = CString::new(tmp.as_str()).unwrap();
    let cname = CString::new(name.as_str()).unwrap();
    let write_res: Result<(), Problem> = (|| {
        let bytes = &req.content.0;
        let mut pos = 0;
        while pos < bytes.len() {
            let n = unsafe {
                libc::write(
                    file.as_raw_fd(),
                    bytes[pos..].as_ptr().cast::<libc::c_void>(),
                    bytes.len() - pos,
                )
            };
            if n < 0 {
                let err = io::Error::last_os_error();
                if err.raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                return Err(config_error("write temporary config file", err));
            }
            if n == 0 {
                return Err(Problem::io("short write to temporary config file"));
            }
            pos += n as usize;
        }
        let sec = (req.mtime_ms / 1000) as i64;
        let nsec = ((req.mtime_ms % 1000) * 1_000_000) as i64;
        let times = [
            libc::timespec {
                tv_sec: sec as _,
                tv_nsec: nsec as _,
            },
            libc::timespec {
                tv_sec: sec as _,
                tv_nsec: nsec as _,
            },
        ];
        if unsafe { libc::futimens(file.as_raw_fd(), times.as_ptr()) } < 0 {
            return Err(config_error(
                "set config timestamp",
                io::Error::last_os_error(),
            ));
        }
        if unsafe { libc::fsync(file.as_raw_fd()) } < 0 {
            return Err(config_error("fsync config file", io::Error::last_os_error()));
        }
        if unsafe {
            libc::renameat(
                dir.as_raw_fd(),
                ctmp.as_ptr(),
                dir.as_raw_fd(),
                cname.as_ptr(),
            )
        } < 0
        {
            return Err(config_error(
                "rename config file",
                io::Error::last_os_error(),
            ));
        }
        let _ = unsafe { libc::fsync(dir.as_raw_fd()) };
        Ok(())
    })();

    if let Err(e) = write_res {
        unsafe {
            libc::unlinkat(dir.as_raw_fd(), ctmp.as_ptr(), 0);
        }
        return Err(e);
    }
    Ok(true)
}
