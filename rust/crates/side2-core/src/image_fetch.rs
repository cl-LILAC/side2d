//! Safe local image fetching (`ImageFetch`) matching `daemon/image_fetch.cpp`.

use std::ffi::CString;
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::path::{Component, Path, PathBuf};

use side2_proto::{ErrorCode, ImageData, ImageFetch, Problem, WireBytes};

const DEFAULT_IMAGE_MAX_BYTES: u32 = 2 * 1024 * 1024;
const MIN_IMAGE_MAX_BYTES: u32 = 1024;
const MAX_IMAGE_MAX_BYTES: u32 = 4 * 1024 * 1024;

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
    for comp in p.components() {
        match comp {
            Component::CurDir => {}
            Component::ParentDir => {
                out.pop();
            }
            c => out.push(c.as_os_str()),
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

fn is_allowed_image_path(
    real: &Path,
    home: &Path,
    tmp_root: &Path,
    var_tmp_root: &Path,
    cwd_root: Option<&Path>,
) -> bool {
    for forbidden in ["/etc", "/proc", "/sys", "/dev"] {
        let fp = Path::new(forbidden);
        if real == fp || inside(real, fp) {
            return false;
        }
    }
    let in_root = inside(real, home)
        || inside(real, tmp_root)
        || inside(real, var_tmp_root)
        || cwd_root.is_some_and(|c| inside(real, c));
    if !in_root {
        return false;
    }
    if inside(real, home) {
        const SENSITIVE: [&str; 11] = [
            ".ssh",
            ".gnupg",
            ".aws",
            ".kube",
            ".docker",
            ".netrc",
            ".npmrc",
            ".pypirc",
            ".git-credentials",
            ".password-store",
            ".pki",
        ];
        if let Ok(rel) = real.strip_prefix(home) {
            if let Some(first) = rel.components().next() {
                let first_s = first.as_os_str().to_string_lossy();
                if SENSITIVE.contains(&first_s.as_ref()) {
                    return false;
                }
            }
        }
        let keyrings = home.join(".local/share/keyrings");
        if real == keyrings || inside(real, &keyrings) {
            return false;
        }
    }
    true
}

pub fn sniff_image_mime(bytes: &[u8]) -> &'static str {
    if bytes.len() >= 8 && &bytes[..8] == b"\x89PNG\r\n\x1a\n" {
        return "image/png";
    }
    if bytes.len() >= 3 && bytes[0] == 0xff && bytes[1] == 0xd8 && bytes[2] == 0xff {
        return "image/jpeg";
    }
    if bytes.len() >= 6 && (&bytes[..6] == b"GIF87a" || &bytes[..6] == b"GIF89a") {
        return "image/gif";
    }
    if bytes.len() >= 2 && bytes[0] == b'B' && bytes[1] == b'M' {
        return "image/bmp";
    }
    if bytes.len() >= 12 && &bytes[..4] == b"RIFF" && &bytes[8..12] == b"WEBP" {
        return "image/webp";
    }
    ""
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

pub fn fetch_image(req: &ImageFetch) -> Result<ImageData, Problem> {
    if req.path.is_empty() || req.path.len() > 4096 || req.path.contains('\0') {
        return Err(Problem::invalid("invalid image path"));
    }
    if req.cwd.len() > 4096 || req.cwd.contains('\0') {
        return Err(Problem::invalid("invalid image cwd"));
    }
    let raw = req.path.strip_prefix("file://").unwrap_or(&req.path);
    if raw.is_empty() {
        return Err(Problem::invalid("empty image path"));
    }

    let home = daemon_home()?;
    let tmp_root = fs::canonicalize("/tmp").unwrap_or_else(|_| PathBuf::from("/tmp"));
    let var_tmp_root = fs::canonicalize("/var/tmp").unwrap_or_else(|_| PathBuf::from("/var/tmp"));

    let cwd_root = if !req.cwd.is_empty() {
        fs::canonicalize(&req.cwd).ok().filter(|c| {
            c == &home
                || inside(c, &home)
                || c == &tmp_root
                || inside(c, &tmp_root)
                || c == &var_tmp_root
                || inside(c, &var_tmp_root)
        })
    } else {
        None
    };

    let candidate = if raw == "~" {
        home.clone()
    } else if let Some(rest) = raw.strip_prefix("~/") {
        home.join(rest)
    } else {
        let p = PathBuf::from(raw);
        if p.is_absolute() {
            p
        } else if !req.cwd.is_empty() {
            let base = PathBuf::from(&req.cwd);
            if !base.is_absolute() {
                return Err(Problem::invalid("image cwd must be absolute"));
            }
            base.join(p)
        } else {
            return Err(Problem::invalid("image path must be absolute"));
        }
    };

    let weak = weakly_canonical(&candidate);
    if !is_allowed_image_path(&weak, &home, &tmp_root, &var_tmp_root, cwd_root.as_deref()) {
        return Err(Problem::invalid("image path outside allowed roots"));
    }

    let real = fs::canonicalize(&candidate).map_err(|e| match e.kind() {
        io::ErrorKind::NotFound => Problem::missing("image file not found"),
        _ => {
            let raw_e = e.raw_os_error().unwrap_or(0);
            if raw_e == libc::ELOOP || raw_e == libc::ENOTDIR || raw_e == libc::ENAMETOOLONG {
                Problem::invalid("invalid image path")
            } else {
                Problem::io(format!("cannot canonicalize image path: {e}"))
            }
        }
    })?;
    if !is_allowed_image_path(&real, &home, &tmp_root, &var_tmp_root, cwd_root.as_deref()) {
        return Err(Problem::invalid("image path outside allowed roots"));
    }

    let limit = if req.max_bytes == 0 {
        DEFAULT_IMAGE_MAX_BYTES
    } else {
        req.max_bytes.clamp(MIN_IMAGE_MAX_BYTES, MAX_IMAGE_MAX_BYTES)
    } as usize;

    let creal = CString::new(real.as_os_str().as_encoded_bytes())
        .map_err(|_| Problem::invalid("invalid image path"))?;
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::lstat(creal.as_ptr(), &mut st) } < 0 {
        let e = io::Error::last_os_error();
        let raw_e = e.raw_os_error().unwrap_or(0);
        let code = if raw_e == libc::ENOENT {
            ErrorCode::Missing
        } else if raw_e == libc::ELOOP || raw_e == libc::ENOTDIR || raw_e == libc::ENAMETOOLONG {
            ErrorCode::Invalid
        } else {
            ErrorCode::Io
        };
        return Err(Problem::new(code, format!("stat image: {e}")));
    }
    if (st.st_mode & libc::S_IFMT) != libc::S_IFREG {
        return Err(Problem::invalid("expected regular image file"));
    }

    let fd = unsafe {
        libc::open(
            creal.as_ptr(),
            libc::O_RDONLY | libc::O_CLOEXEC | libc::O_NOFOLLOW | libc::O_NONBLOCK | libc::O_NOCTTY,
        )
    };
    if fd < 0 {
        let e = io::Error::last_os_error();
        let raw_e = e.raw_os_error().unwrap_or(0);
        let code = if raw_e == libc::ENOENT {
            ErrorCode::Missing
        } else if raw_e == libc::ELOOP
            || raw_e == libc::ENOTDIR
            || raw_e == libc::ENAMETOOLONG
            || raw_e == libc::ENXIO
        {
            ErrorCode::Invalid
        } else {
            ErrorCode::Io
        };
        return Err(Problem::new(code, format!("open image: {e}")));
    }
    let file = unsafe { OwnedFd::from_raw_fd(fd) };
    if unsafe { libc::fstat(file.as_raw_fd(), &mut st) } < 0 {
        return Err(Problem::io(format!(
            "fstat image: {}",
            io::Error::last_os_error()
        )));
    }
    if (st.st_mode & libc::S_IFMT) != libc::S_IFREG {
        return Err(Problem::invalid("expected regular image file"));
    }
    if st.st_size < 0 || (st.st_size as usize) > limit {
        return Err(Problem::limit("image exceeds max_bytes"));
    }

    let mut bytes = Vec::with_capacity(st.st_size as usize);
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
            return Err(Problem::io(format!("read image: {err}")));
        }
        if n == 0 {
            break;
        }
        if bytes.len() + (n as usize) > limit {
            return Err(Problem::limit("image exceeds max_bytes"));
        }
        bytes.extend_from_slice(&buf[..n as usize]);
    }
    let mime = sniff_image_mime(&bytes);
    if mime.is_empty() {
        return Err(Problem::invalid("unsupported or non-image file"));
    }

    Ok(ImageData {
        path: real.to_string_lossy().into_owned(),
        mime_type: mime.to_string(),
        mtime_ms: file_mtime_ms(&st),
        bytes: WireBytes(bytes),
    })
}
