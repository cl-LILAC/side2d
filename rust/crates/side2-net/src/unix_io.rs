//! Raw Linux `epoll` (via `rustix`), `signalfd`, and Unix domain socket helpers.

use std::ffi::CString;
use std::io;
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, FromRawFd, OwnedFd, RawFd};
use std::path::Path;

use rustix::event::epoll;
use side2_core::private_directory;
use side2_proto::{decode, encode, payload_size, Packet, Problem};
use side2_vt::steady_now_ms;

pub struct Epoll {
    fd: OwnedFd,
    paused: std::cell::RefCell<Vec<(RawFd, u64)>>,
}

impl Epoll {
    pub fn new() -> Result<Self, Problem> {
        let fd = epoll::create(epoll::CreateFlags::CLOEXEC)
            .map_err(|e| Problem::io(format!("epoll_create1: {e}")))?;
        Ok(Self {
            fd,
            paused: Default::default(),
        })
    }

    pub fn add(&self, raw_fd: RawFd, flags: epoll::EventFlags) -> Result<(), Problem> {
        let bfd = unsafe { BorrowedFd::borrow_raw(raw_fd) };
        epoll::add(
            self.fd.as_fd(),
            bfd,
            epoll::EventData::new_u64(raw_fd as u64),
            flags,
        )
        .map_err(|e| Problem::io(format!("epoll_ctl ADD fd={raw_fd}: {e}")))
    }

    pub fn modify(&self, raw_fd: RawFd, flags: epoll::EventFlags) -> Result<(), Problem> {
        let bfd = unsafe { BorrowedFd::borrow_raw(raw_fd) };
        epoll::modify(
            self.fd.as_fd(),
            bfd,
            epoll::EventData::new_u64(raw_fd as u64),
            flags,
        )
        .map_err(|e| Problem::io(format!("epoll_ctl MOD fd={raw_fd}: {e}")))
    }

    pub fn delete(&self, raw_fd: RawFd) {
        self.paused.borrow_mut().retain(|&(fd, _)| fd != raw_fd);
        let bfd = unsafe { BorrowedFd::borrow_raw(raw_fd) };
        let _ = epoll::delete(self.fd.as_fd(), bfd);
    }

    // A level-triggered listener stays readable on EMFILE. Temporarily
    // disarm just that listener so existing sessions keep making progress.
    pub fn accept_error(&self, fd: RawFd, source: &str, err: io::Error) {
        if matches!(
            err.raw_os_error(),
            Some(libc::EMFILE | libc::ENFILE | libc::ENOBUFS | libc::ENOMEM)
        ) {
            side2_core::log_warn("io", &format!("{source} failed: {err}"));
            if self.modify(fd, epoll::EventFlags::empty()).is_ok() {
                self.paused.borrow_mut().push((fd, steady_now_ms() + 250));
            }
        }
    }

    pub fn wait(&self, events: &mut epoll::EventVec, timeout_ms: i32) -> Result<(), Problem> {
        let mut timeout_ms = timeout_ms;
        if !self.paused.borrow().is_empty() {
            let now = steady_now_ms();
            self.paused.borrow_mut().retain(|&(fd, due)| {
                if due <= now {
                    let _ = self.modify(fd, epoll::EventFlags::IN);
                    return false;
                }
                timeout_ms = timeout_ms.min((due - now) as i32);
                true
            });
        }
        events.clear();
        match epoll::wait(self.fd.as_fd(), events, timeout_ms) {
            Ok(()) => Ok(()),
            Err(rustix::io::Errno::INTR) => Ok(()),
            Err(e) => Err(Problem::io(format!("epoll_wait: {e}"))),
        }
    }
}

pub fn create_signalfd() -> Result<OwnedFd, Problem> {
    unsafe {
        let mut mask: libc::sigset_t = std::mem::zeroed();
        libc::sigemptyset(&mut mask);
        // SIGPIPE is deliberately absent. The Rust runtime ignores it, so a
        // write to a closed pipe fails with EPIPE; routing it here would
        // make one such write look like a shutdown request.
        for sig in [libc::SIGTERM, libc::SIGINT, libc::SIGCHLD] {
            libc::sigaddset(&mut mask, sig);
        }
        if libc::sigprocmask(libc::SIG_BLOCK, &mask, std::ptr::null_mut()) != 0 {
            return Err(Problem::io(format!(
                "sigprocmask: {}",
                io::Error::last_os_error()
            )));
        }
        let fd = libc::signalfd(-1, &mask, libc::SFD_CLOEXEC | libc::SFD_NONBLOCK);
        if fd < 0 {
            return Err(Problem::io(format!(
                "signalfd: {}",
                io::Error::last_os_error()
            )));
        }
        Ok(OwnedFd::from_raw_fd(fd))
    }
}

pub fn read_signalfd(fd: RawFd) -> Option<u32> {
    let mut info: libc::signalfd_siginfo = unsafe { std::mem::zeroed() };
    let n = unsafe {
        libc::read(
            fd,
            (&mut info as *mut libc::signalfd_siginfo).cast::<libc::c_void>(),
            std::mem::size_of::<libc::signalfd_siginfo>(),
        )
    };
    if n == std::mem::size_of::<libc::signalfd_siginfo>() as isize {
        Some(info.ssi_signo)
    } else {
        None
    }
}

pub fn create_eventfd() -> Result<OwnedFd, Problem> {
    let fd = unsafe { libc::eventfd(0, libc::EFD_CLOEXEC | libc::EFD_NONBLOCK) };
    if fd < 0 {
        return Err(Problem::io(format!(
            "eventfd: {}",
            io::Error::last_os_error()
        )));
    }
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
}

pub fn signal_eventfd(fd: RawFd) {
    let val: u64 = 1;
    unsafe {
        let _ = libc::write(
            fd,
            (&val as *const u64).cast::<libc::c_void>(),
            std::mem::size_of::<u64>(),
        );
    }
}

pub fn drain_eventfd(fd: RawFd) {
    let mut val: u64 = 0;
    loop {
        let n = unsafe {
            libc::read(
                fd,
                (&mut val as *mut u64).cast::<libc::c_void>(),
                std::mem::size_of::<u64>(),
            )
        };
        if n <= 0 {
            break;
        }
    }
}

pub fn unix_sockaddr(path: &Path) -> Result<libc::sockaddr_un, Problem> {
    let bytes = path.as_os_str().as_encoded_bytes();
    let mut addr: libc::sockaddr_un = unsafe { std::mem::zeroed() };
    addr.sun_family = libc::AF_UNIX as libc::sa_family_t;
    if bytes.is_empty() || bytes.len() >= addr.sun_path.len() || bytes.contains(&0) {
        return Err(Problem::invalid(format!(
            "invalid unix socket path: {}",
            path.display()
        )));
    }
    unsafe {
        std::ptr::copy_nonoverlapping(
            bytes.as_ptr(),
            addr.sun_path.as_mut_ptr().cast::<u8>(),
            bytes.len(),
        );
    }
    Ok(addr)
}

pub fn peer_cred(fd: RawFd) -> Option<(u32, i32)> {
    let mut cred: libc::ucred = unsafe { std::mem::zeroed() };
    let mut len = std::mem::size_of::<libc::ucred>() as libc::socklen_t;
    let rc = unsafe {
        libc::getsockopt(
            fd,
            libc::SOL_SOCKET,
            libc::SO_PEERCRED,
            (&mut cred as *mut libc::ucred).cast::<libc::c_void>(),
            &mut len,
        )
    };
    if rc == 0 && len == std::mem::size_of::<libc::ucred>() as libc::socklen_t {
        Some((cred.uid, cred.pid))
    } else {
        None
    }
}

pub fn peer_is_euid(fd: RawFd) -> bool {
    peer_cred(fd).is_some_and(|(uid, _)| uid == unsafe { libc::geteuid() })
}

pub fn bind_unix_listener(path: &Path, backlog: i32) -> Result<OwnedFd, Problem> {
    if let Some(parent) = path.parent() {
        private_directory(parent)?;
    }
    let addr = unix_sockaddr(path)?;
    let _ = std::fs::remove_file(path);
    let fd = unsafe {
        libc::socket(
            libc::AF_UNIX,
            libc::SOCK_STREAM | libc::SOCK_CLOEXEC | libc::SOCK_NONBLOCK,
            0,
        )
    };
    if fd < 0 {
        return Err(Problem::io(format!(
            "unix socket: {}",
            io::Error::last_os_error()
        )));
    }
    let owned = unsafe { OwnedFd::from_raw_fd(fd) };
    let rc = unsafe {
        libc::bind(
            owned.as_raw_fd(),
            (&addr as *const libc::sockaddr_un).cast::<libc::sockaddr>(),
            std::mem::size_of::<libc::sockaddr_un>() as libc::socklen_t,
        )
    };
    if rc != 0 {
        return Err(Problem::io(format!(
            "bind {}: {}",
            path.display(),
            io::Error::last_os_error()
        )));
    }
    let cpath = CString::new(path.as_os_str().as_encoded_bytes())
        .map_err(|_| Problem::invalid("invalid unix path"))?;
    if unsafe { libc::chmod(cpath.as_ptr(), 0o600) } != 0 {
        let _ = std::fs::remove_file(path);
        return Err(Problem::io(format!(
            "chmod {}: {}",
            path.display(),
            io::Error::last_os_error()
        )));
    }
    if unsafe { libc::listen(owned.as_raw_fd(), backlog) } != 0 {
        let _ = std::fs::remove_file(path);
        return Err(Problem::io(format!(
            "listen {}: {}",
            path.display(),
            io::Error::last_os_error()
        )));
    }
    Ok(owned)
}

pub fn accept_unix_nonblock(ep: &Epoll, listener_fd: RawFd, source: &str) -> Option<OwnedFd> {
    let fd = unsafe {
        libc::accept4(
            listener_fd,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            libc::SOCK_NONBLOCK | libc::SOCK_CLOEXEC,
        )
    };
    if fd < 0 {
        ep.accept_error(listener_fd, source, io::Error::last_os_error());
        return None;
    }
    let owned = unsafe { OwnedFd::from_raw_fd(fd) };
    if !peer_is_euid(owned.as_raw_fd()) {
        return None;
    }
    Some(owned)
}

pub fn set_socket_timeouts(fd: RawFd, timeout_ms: u64) {
    let tv = libc::timeval {
        tv_sec: (timeout_ms / 1000) as _,
        tv_usec: ((timeout_ms % 1000) * 1000) as _,
    };
    unsafe {
        libc::setsockopt(
            fd,
            libc::SOL_SOCKET,
            libc::SO_RCVTIMEO,
            (&tv as *const libc::timeval).cast::<libc::c_void>(),
            std::mem::size_of::<libc::timeval>() as libc::socklen_t,
        );
        libc::setsockopt(
            fd,
            libc::SOL_SOCKET,
            libc::SO_SNDTIMEO,
            (&tv as *const libc::timeval).cast::<libc::c_void>(),
            std::mem::size_of::<libc::timeval>() as libc::socklen_t,
        );
    }
}

pub fn set_nonblock(fd: RawFd) -> Result<(), Problem> {
    unsafe {
        let fl = libc::fcntl(fd, libc::F_GETFL);
        if fl < 0 || libc::fcntl(fd, libc::F_SETFL, fl | libc::O_NONBLOCK) < 0 {
            return Err(Problem::io("fcntl O_NONBLOCK failed"));
        }
    }
    Ok(())
}

pub fn write_all_blocking(fd: RawFd, mut data: &[u8], deadline_ms: u64) -> Result<(), Problem> {
    while !data.is_empty() {
        let n = unsafe {
            libc::send(
                fd,
                data.as_ptr().cast::<libc::c_void>(),
                data.len(),
                libc::MSG_NOSIGNAL,
            )
        };
        if n < 0 {
            let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
            if err == libc::EINTR {
                if deadline_ms > 0 && steady_now_ms() >= deadline_ms {
                    return Err(Problem::io("holder write timeout"));
                }
                continue;
            }
            if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                let wait_ms = if deadline_ms > 0 {
                    let now = steady_now_ms();
                    if now >= deadline_ms {
                        return Err(Problem::io("holder write timeout"));
                    }
                    (deadline_ms - now).min(2000) as i32
                } else {
                    2000
                };
                let mut pfd = libc::pollfd {
                    fd,
                    events: libc::POLLOUT,
                    revents: 0,
                };
                let r = unsafe { libc::poll(&mut pfd, 1, wait_ms) };
                if r < 0 && io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                if r <= 0 {
                    return Err(Problem::io("holder write timeout"));
                }
                continue;
            }
            return Err(Problem::io("holder write failed"));
        }
        if n == 0 {
            return Err(Problem::io("holder write failed"));
        }
        data = &data[n as usize..];
    }
    Ok(())
}

pub fn read_exact_blocking(fd: RawFd, mut dst: &mut [u8], deadline_ms: u64) -> Result<(), Problem> {
    while !dst.is_empty() {
        let n = unsafe { libc::recv(fd, dst.as_mut_ptr().cast::<libc::c_void>(), dst.len(), 0) };
        if n < 0 {
            let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
            if err == libc::EINTR {
                if deadline_ms > 0 && steady_now_ms() >= deadline_ms {
                    return Err(Problem::io("holder read timeout"));
                }
                continue;
            }
            if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                let wait_ms = if deadline_ms > 0 {
                    let now = steady_now_ms();
                    if now >= deadline_ms {
                        return Err(Problem::io("holder read timeout"));
                    }
                    (deadline_ms - now).min(2500) as i32
                } else {
                    2500
                };
                let mut pfd = libc::pollfd {
                    fd,
                    events: libc::POLLIN,
                    revents: 0,
                };
                let r = unsafe { libc::poll(&mut pfd, 1, wait_ms) };
                if r < 0 && io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                if r <= 0 {
                    return Err(Problem::io("holder read timeout"));
                }
                continue;
            }
            return Err(Problem::io("holder disconnected"));
        }
        if n == 0 {
            return Err(Problem::io("holder disconnected"));
        }
        dst = &mut dst[n as usize..];
    }
    Ok(())
}

pub fn read_packet_blocking(fd: RawFd, deadline_ms: u64) -> Result<Packet, Problem> {
    let mut prefix = [0u8; 4];
    read_exact_blocking(fd, &mut prefix, deadline_ms)?;
    let len = payload_size(&prefix)? as usize;
    let mut payload = vec![0u8; len];
    read_exact_blocking(fd, &mut payload, deadline_ms)?;
    decode(&payload)
}

pub fn send_packet_blocking(fd: RawFd, pkt: &Packet, deadline_ms: u64) -> Result<(), Problem> {
    let bytes = encode(pkt)?;
    write_all_blocking(fd, &bytes, deadline_ms)
}
