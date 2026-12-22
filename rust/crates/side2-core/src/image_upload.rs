//! Validated temporary PNG image upload storage matching `daemon/image_upload.{hpp,cpp}`.
//! Pure-Rust PNG chunk/CRC32/pixel decoder via `png` + `crc32fast` (zero libpng/zlib).

use std::ffi::CString;
use std::fs;
use std::io::Cursor;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::path::Path;
use std::time::{SystemTime, UNIX_EPOCH};

use rand::RngCore;
use side2_proto::{ImageUpload, ImageUploaded, Problem};

use crate::config_store::sha256_hex;
use crate::fs_util::private_directory;

pub const MAX_UPLOAD_BYTES: usize = 2 * 1024 * 1024;
pub const IMAGE_STORAGE_FULL: &str = "temporary image storage is full";
pub const IMAGE_PEER_UNSUPPORTED: &str = "peer lacks image upload support";

const MAX_FILES: usize = 128;
const MAX_TOTAL_BYTES: usize = 64 * 1024 * 1024;
const LIFETIME_SECS: i64 = 24 * 60 * 60;

pub fn validate_png(bytes: &[u8]) -> Result<(), Problem> {
    if bytes.len() > MAX_UPLOAD_BYTES {
        return Err(Problem::limit("PNG exceeds 2 MiB"));
    }
    let invalid = || Problem::invalid("invalid PNG image");
    if bytes.len() < 8 || &bytes[..8] != b"\x89PNG\r\n\x1a\n" {
        return Err(invalid());
    }
    let mut offset = 8usize;
    let mut chunks = 0usize;
    loop {
        if chunks >= 4096 || bytes.len().saturating_sub(offset) < 12 {
            return Err(invalid());
        }
        chunks += 1;
        let chunk = &bytes[offset..];
        let size = u32::from_be_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]) as usize;
        let ctype = &chunk[4..8];
        if size > chunk.len() - 12
            || matches!(
                ctype,
                b"acTL" | b"fcTL" | b"fdAT" | b"iCCP" | b"zTXt" | b"iTXt"
            )
        {
            return Err(invalid());
        }
        let expected_crc = u32::from_be_bytes([
            chunk[8 + size],
            chunk[9 + size],
            chunk[10 + size],
            chunk[11 + size],
        ]);
        let actual_crc = crc32fast::hash(&chunk[4..8 + size]);
        if actual_crc != expected_crc {
            return Err(invalid());
        }
        offset += size + 12;
        if ctype == b"IEND" {
            if offset != bytes.len()
                || &chunk[..12] != b"\x00\x00\x00\x00IEND\xae\x42\x60\x82"
            {
                return Err(invalid());
            }
            break;
        }
    }

    let mut decoder = png::Decoder::new(Cursor::new(bytes));
    decoder.set_transformations(png::Transformations::EXPAND | png::Transformations::STRIP_16);
    let mut reader = decoder.read_info().map_err(|_| invalid())?;
    let info = reader.info();
    if info.width == 0
        || info.height == 0
        || info.width > 4096
        || info.height > 4096
        || (info.width as u64) * (info.height as u64) > 4 * 1024 * 1024
    {
        return Err(Problem::limit("PNG dimensions exceed upload limits"));
    }
    let buf_size = reader.output_buffer_size();
    let mut buf = vec![0u8; buf_size];
    reader.next_frame(&mut buf).map_err(|_| invalid())?;
    Ok(())
}

fn generated_name(name: &str) -> bool {
    let Some(rest) = name.strip_prefix('s') else {
        return false;
    };
    let Some(sep) = rest.find('-') else {
        return false;
    };
    if sep == 0 || sep > 20 {
        return false;
    }
    let digits = &rest[..sep];
    if !digits.bytes().all(|b| b.is_ascii_digit()) {
        return false;
    }
    let tail = &rest[sep + 1..];
    let Some(hex_part) = tail.strip_suffix(".png") else {
        return false;
    };
    hex_part.len() == 32
        && hex_part
            .bytes()
            .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
}

fn reserve_space(dir: &Path, dir_fd: RawFd, incoming: usize) -> Result<(), Problem> {
    let mut total = incoming;
    let mut count = 0usize;
    let mut scanned = 0usize;
    let now_s = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0);
    let cutoff = now_s - LIFETIME_SECS;
    let my_uid = unsafe { libc::geteuid() };

    let entries = fs::read_dir(dir)
        .map_err(|e| Problem::io(format!("read upload directory: {e}")))?;
    for entry in entries.flatten() {
        scanned += 1;
        if scanned > 512 {
            return Err(Problem::limit("image upload directory needs cleanup"));
        }
        let name = entry.file_name().to_string_lossy().into_owned();
        if !generated_name(&name) {
            continue;
        }
        let Ok(cname) = CString::new(name.as_str()) else {
            continue;
        };
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        if unsafe { libc::fstatat(dir_fd, cname.as_ptr(), &mut st, libc::AT_SYMLINK_NOFOLLOW) } < 0
        {
            if std::io::Error::last_os_error().raw_os_error() == Some(libc::ENOENT) {
                continue;
            }
            return Err(Problem::io("cannot inspect previous uploads"));
        }
        if (st.st_mode & libc::S_IFMT) != libc::S_IFREG || st.st_uid != my_uid {
            continue;
        }
        if (st.st_mtime as i64) <= cutoff && unsafe { libc::unlinkat(dir_fd, cname.as_ptr(), 0) } == 0
        {
            continue;
        }
        count += 1;
        total += (st.st_size.max(0) as usize).min(MAX_TOTAL_BYTES);
    }
    if count >= MAX_FILES || total > MAX_TOTAL_BYTES {
        return Err(Problem::limit(IMAGE_STORAGE_FULL));
    }
    Ok(())
}

fn random_hex_16() -> String {
    let mut raw = [0u8; 16];
    rand::rngs::OsRng.fill_bytes(&mut raw);
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(32);
    for b in raw {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0xf) as usize] as char);
    }
    out
}

pub fn store_image_upload(
    state_dir: &Path,
    request: &ImageUpload,
) -> Result<ImageUploaded, Problem> {
    validate_png(&request.png.0)?;
    let euid = unsafe { libc::geteuid() };
    let hash_prefix = &sha256_hex(state_dir.to_string_lossy().as_bytes())[..12];
    let dir = Path::new("/tmp").join(format!("side2-images-{euid}-{hash_prefix}"));
    private_directory(&dir)?;

    let cdir = CString::new(dir.as_os_str().as_encoded_bytes())
        .map_err(|_| Problem::invalid("invalid upload dir"))?;
    let root_raw = unsafe {
        libc::open(
            cdir.as_ptr(),
            libc::O_DIRECTORY | libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_RDONLY,
        )
    };
    if root_raw < 0 {
        return Err(Problem::io("cannot open private upload directory"));
    }
    let root = unsafe { OwnedFd::from_raw_fd(root_raw) };

    reserve_space(&dir, root.as_raw_fd(), request.png.0.len())?;

    let name = format!("s{}-{}.png", request.session_id.0, random_hex_16());
    let cname = CString::new(name.as_str()).unwrap();
    let fd_raw = unsafe {
        libc::openat(
            root.as_raw_fd(),
            cname.as_ptr(),
            libc::O_WRONLY | libc::O_CREAT | libc::O_EXCL | libc::O_NOFOLLOW | libc::O_CLOEXEC,
            0o600,
        )
    };
    if fd_raw < 0 {
        return Err(Problem::io("cannot create private upload"));
    }
    let file = unsafe { OwnedFd::from_raw_fd(fd_raw) };
    let write_res: Result<(), Problem> = (|| {
        let mut left = request.png.0.as_slice();
        while !left.is_empty() {
            let n = unsafe {
                libc::write(
                    file.as_raw_fd(),
                    left.as_ptr().cast::<libc::c_void>(),
                    left.len(),
                )
            };
            if n < 0 {
                if std::io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                return Err(Problem::io("cannot store image"));
            }
            if n == 0 {
                return Err(Problem::io("cannot store image"));
            }
            left = &left[n as usize..];
        }
        Ok(())
    })();
    drop(file);
    if let Err(e) = write_res {
        unsafe {
            libc::unlinkat(root.as_raw_fd(), cname.as_ptr(), 0);
        }
        return Err(e);
    }

    Ok(ImageUploaded {
        session_id: request.session_id,
        path: dir.join(&name).to_string_lossy().into_owned(),
        size_bytes: request.png.0.len() as u32,
    })
}
