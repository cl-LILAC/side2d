//! Shared UDS binary IPC client, RFC 6455 `ws_v2` UDS client, and `side2ctl connect`
//! stdio-to-socket raw bridge.

use std::collections::VecDeque;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::path::{Path, PathBuf};

use rand::RngCore;
use serde_json::{json, Value};
use side2_net::unix_io::{
    peer_is_euid, read_packet_blocking, send_packet_blocking, set_nonblock, set_socket_timeouts,
    unix_sockaddr,
};
use side2_proto::{ErrorResponse, Message, Packet, Problem, RequestId};
use side2_vt::steady_now_ms;

pub fn connect_unix_local(path: &Path, timeout_ms: u64) -> Result<OwnedFd, Problem> {
    let addr = unix_sockaddr(path)?;
    let fd = unsafe {
        libc::socket(
            libc::AF_UNIX,
            libc::SOCK_STREAM | libc::SOCK_CLOEXEC,
            0,
        )
    };
    if fd < 0 {
        return Err(Problem::io(format!(
            "socket: {}",
            io::Error::last_os_error()
        )));
    }
    let owned = unsafe { OwnedFd::from_raw_fd(fd) };
    if timeout_ms > 0 {
        set_socket_timeouts(owned.as_raw_fd(), timeout_ms);
    }
    let rc = unsafe {
        libc::connect(
            owned.as_raw_fd(),
            (&addr as *const libc::sockaddr_un).cast::<libc::sockaddr>(),
            std::mem::size_of::<libc::sockaddr_un>() as libc::socklen_t,
        )
    };
    if rc != 0 {
        return Err(Problem::io(format!(
            "connect {}: {}",
            path.display(),
            io::Error::last_os_error()
        )));
    }
    if !peer_is_euid(owned.as_raw_fd()) {
        return Err(Problem::invalid("unexpected daemon uid (SO_PEERCRED mismatch)"));
    }
    Ok(owned)
}

pub struct IpcClient {
    pub fd: OwnedFd,
    next_seq: u64,
}

impl IpcClient {
    pub fn connect(path: &Path, timeout_ms: u64) -> Result<Self, Problem> {
        let fd = connect_unix_local(path, timeout_ms)?;
        Ok(Self { fd, next_seq: 0 })
    }

    pub fn raw_fd(&self) -> RawFd {
        self.fd.as_raw_fd()
    }

    pub fn call(&mut self, msg: Message, timeout_ms: u64) -> Result<Message, Problem> {
        self.next_seq += 1;
        let rid = RequestId(self.next_seq);
        let deadline = if timeout_ms > 0 {
            steady_now_ms().saturating_add(timeout_ms)
        } else {
            0
        };
        send_packet_blocking(
            self.fd.as_raw_fd(),
            &Packet {
                request_id: rid,
                message: msg,
            },
            deadline,
        )?;
        loop {
            let pkt = read_packet_blocking(self.fd.as_raw_fd(), deadline)?;
            if pkt.request_id != rid {
                continue;
            }
            if let Message::ErrorResponse(ErrorResponse { code, message }) = pkt.message {
                return Err(Problem::new(code, message));
            }
            return Ok(pkt.message);
        }
    }

    pub fn recv_packet(&self, timeout_ms: u64) -> Result<Packet, Problem> {
        let deadline = if timeout_ms > 0 {
            steady_now_ms().saturating_add(timeout_ms)
        } else {
            0
        };
        read_packet_blocking(self.fd.as_raw_fd(), deadline)
    }
}

pub fn derive_ws_unix_path(ipc_sock: &Path, explicit_ws: Option<&Path>) -> PathBuf {
    if let Some(p) = explicit_ws {
        if !p.as_os_str().is_empty() {
            return p.to_path_buf();
        }
    }
    if let Ok(env) = std::env::var("SIDE2_WS_UNIX") {
        if !env.is_empty() {
            return PathBuf::from(env);
        }
    }
    ipc_sock
        .parent()
        .unwrap_or_else(|| Path::new("."))
        .join("ws.sock")
}

fn write_all_fd(fd: RawFd, mut data: &[u8]) -> Result<(), Problem> {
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
                continue;
            }
            return Err(Problem::io(format!("ws_v2 send failed: {err}")));
        }
        if n == 0 {
            return Err(Problem::io("ws_v2 send closed"));
        }
        data = &data[n as usize..];
    }
    Ok(())
}

fn send_ws_masked_frame(fd: RawFd, opcode: u8, payload: &[u8]) -> Result<(), Problem> {
    let mut mask = [0u8; 4];
    rand::rngs::OsRng.fill_bytes(&mut mask);
    let mut frame = Vec::with_capacity(14 + payload.len());
    frame.push(0x80 | (opcode & 0x0f));
    let len = payload.len();
    if len < 126 {
        frame.push(0x80 | (len as u8));
    } else if len <= 0xffff {
        frame.push(0x80 | 126);
        frame.push(((len >> 8) & 0xff) as u8);
        frame.push((len & 0xff) as u8);
    } else {
        frame.push(0x80 | 127);
        frame.extend_from_slice(&(len as u64).to_be_bytes());
    }
    frame.extend_from_slice(&mask);
    for (k, &b) in payload.iter().enumerate() {
        frame.push(b ^ mask[k & 3]);
    }
    write_all_fd(fd, &frame)
}

fn read_ws_frame(fd: RawFd, buf: &mut Vec<u8>) -> Result<(u8, Vec<u8>), Problem> {
    let ensure = |buf: &mut Vec<u8>, need: usize| -> Result<(), Problem> {
        let mut tmp = [0u8; 8192];
        while buf.len() < need {
            let n = unsafe {
                libc::recv(fd, tmp.as_mut_ptr().cast::<libc::c_void>(), tmp.len(), 0)
            };
            if n < 0 {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::EINTR {
                    continue;
                }
                return Err(Problem::io("ws_v2 connection closed unexpectedly"));
            }
            if n == 0 {
                return Err(Problem::io("ws_v2 connection closed unexpectedly"));
            }
            buf.extend_from_slice(&tmp[..n as usize]);
        }
        Ok(())
    };
    ensure(buf, 2)?;
    let b0 = buf[0];
    let b1 = buf[1];
    let op = b0 & 0x0f;
    let mut plen = (b1 & 0x7f) as u64;
    let mut hdr = 2usize;
    if plen == 126 {
        ensure(buf, 4)?;
        plen = u16::from_be_bytes([buf[2], buf[3]]) as u64;
        hdr = 4;
    } else if plen == 127 {
        ensure(buf, 10)?;
        plen = u64::from_be_bytes([
            buf[2], buf[3], buf[4], buf[5], buf[6], buf[7], buf[8], buf[9],
        ]);
        hdr = 10;
    }
    let masked = (b1 & 0x80) != 0;
    let total = hdr + if masked { 4 } else { 0 } + (plen as usize);
    ensure(buf, total)?;
    let start = hdr + if masked { 4 } else { 0 };
    let mut out = buf[start..total].to_vec();
    if masked {
        let m = [buf[hdr], buf[hdr + 1], buf[hdr + 2], buf[hdr + 3]];
        for (k, b) in out.iter_mut().enumerate() {
            *b ^= m[k & 3];
        }
    }
    buf.drain(..total);
    Ok((op, out))
}

pub fn ws_v2_call(
    ws_sock_path: &Path,
    method: &str,
    params: Value,
    timeout_sec: u64,
    mut welcome_out: Option<&mut Value>,
) -> Result<Value, Problem> {
    let fd = connect_unix_local(ws_sock_path, timeout_sec * 1000)?;
    let raw_fd = fd.as_raw_fd();

    let upgrade = "GET /v2 HTTP/1.1\r\n\
        Host: localhost\r\n\
        Upgrade: websocket\r\n\
        Connection: Upgrade\r\n\
        Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\
        Sec-WebSocket-Version: 13\r\n\
        Sec-WebSocket-Protocol: side2.v2\r\n\r\n";
    write_all_fd(raw_fd, upgrade.as_bytes())?;

    let mut buf = Vec::new();
    let mut tmp = [0u8; 4096];
    let hdr_end = loop {
        if let Some(pos) = buf.windows(4).position(|w| w == b"\r\n\r\n") {
            break pos;
        }
        let n = unsafe {
            libc::recv(raw_fd, tmp.as_mut_ptr().cast::<libc::c_void>(), tmp.len(), 0)
        };
        if n < 0 {
            let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
            if err == libc::EINTR {
                continue;
            }
            return Err(Problem::io("ws_v2 handshake closed unexpectedly"));
        }
        if n == 0 {
            return Err(Problem::io("ws_v2 handshake closed unexpectedly"));
        }
        buf.extend_from_slice(&tmp[..n as usize]);
        if buf.len() > 16384 {
            return Err(Problem::limit("ws_v2 handshake header too large"));
        }
    };
    let head = String::from_utf8_lossy(&buf[..hdr_end]).to_string();
    buf.drain(..hdr_end + 4);
    if !head.contains(" 101 ") {
        let first = head.lines().next().unwrap_or(&head);
        return Err(Problem::io(format!("ws_v2 upgrade rejected: {first}")));
    }

    let req = json!({
        "id": 1,
        "type": method,
        "payload": params,
    });
    send_ws_masked_frame(raw_fd, 0x1, req.to_string().as_bytes())?;

    loop {
        let (op, payload) = read_ws_frame(raw_fd, &mut buf)?;
        if op == 0x9 {
            send_ws_masked_frame(raw_fd, 0xA, &payload)?;
            continue;
        }
        if op == 0x8 {
            return Err(Problem::io("ws_v2 closed before response"));
        }
        if op != 0x1 {
            continue;
        }
        let msg: Value = serde_json::from_slice(&payload)
            .map_err(|e| Problem::invalid(format!("invalid ws_v2 JSON: {e}")))?;
        if msg.get("type").and_then(|v| v.as_str()) == Some("welcome") {
            if let Some(w) = welcome_out.as_deref_mut() {
                *w = msg;
            }
            continue;
        }
        if msg.get("type").and_then(|v| v.as_str()) != Some("response") {
            continue;
        }
        if msg.get("id") != Some(&json!(1)) {
            continue;
        }
        if !msg.get("ok").and_then(|v| v.as_bool()).unwrap_or(false) {
            let emsg = msg
                .get("error")
                .and_then(|e| e.get("message"))
                .and_then(|v| v.as_str())
                .unwrap_or("request failed");
            return Err(Problem::invalid(emsg));
        }
        return Ok(msg.get("payload").cloned().unwrap_or_else(|| json!({})));
    }
}

pub fn stdio_connect_bridge(sock_fd: RawFd) -> i32 {
    unsafe {
        libc::signal(libc::SIGPIPE, libc::SIG_IGN);
    }
    let _ = set_nonblock(libc::STDIN_FILENO);
    let _ = set_nonblock(libc::STDOUT_FILENO);
    let _ = set_nonblock(sock_fd);

    const HIGH_WATER: usize = 1 << 20;
    let mut to_sock: VecDeque<u8> = VecDeque::new();
    let mut to_out: VecDeque<u8> = VecDeque::new();
    let mut in_eof = false;
    let mut sock_eof = false;
    let mut buf = [0u8; 32768];

    while !(in_eof && to_sock.is_empty()) && !(sock_eof && to_out.is_empty()) {
        let mut pfds = [
            libc::pollfd {
                fd: if !in_eof && to_sock.len() < HIGH_WATER {
                    libc::STDIN_FILENO
                } else {
                    -1
                },
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: sock_fd,
                events: (if !sock_eof && to_out.len() < HIGH_WATER {
                    libc::POLLIN
                } else {
                    0
                }) | (if !to_sock.is_empty() { libc::POLLOUT } else { 0 }),
                revents: 0,
            },
            libc::pollfd {
                fd: if !to_out.is_empty() {
                    libc::STDOUT_FILENO
                } else {
                    -1
                },
                events: libc::POLLOUT,
                revents: 0,
            },
        ];
        let rc = unsafe { libc::poll(pfds.as_mut_ptr(), 3, -1) };
        if rc < 0 {
            if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            return 1;
        }
        if pfds[0].fd >= 0 && (pfds[0].revents & (libc::POLLIN | libc::POLLHUP | libc::POLLERR)) != 0 {
            let n = unsafe {
                libc::read(
                    libc::STDIN_FILENO,
                    buf.as_mut_ptr().cast::<libc::c_void>(),
                    buf.len(),
                )
            };
            if n > 0 {
                to_sock.extend(&buf[..n as usize]);
            } else if n == 0 {
                in_eof = true;
            } else {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err != libc::EAGAIN && err != libc::EINTR {
                    in_eof = true;
                }
            }
        }
        if (pfds[1].revents & (libc::POLLIN | libc::POLLHUP | libc::POLLERR)) != 0 {
            let n = unsafe {
                libc::read(sock_fd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len())
            };
            if n > 0 {
                to_out.extend(&buf[..n as usize]);
            } else if n == 0 {
                sock_eof = true;
            } else {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err != libc::EAGAIN && err != libc::EINTR {
                    sock_eof = true;
                }
            }
        }
        if !to_sock.is_empty() && (pfds[1].revents & libc::POLLOUT) != 0 {
            let (s1, _) = to_sock.as_slices();
            let chunk = s1.len().min(buf.len());
            let n = unsafe {
                libc::write(sock_fd, s1.as_ptr().cast::<libc::c_void>(), chunk)
            };
            if n > 0 {
                to_sock.drain(..n as usize);
            } else if n < 0 {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err != libc::EAGAIN && err != libc::EINTR {
                    return 1;
                }
            }
        }
        if !to_out.is_empty()
            && (pfds[2].revents & (libc::POLLOUT | libc::POLLERR | libc::POLLHUP)) != 0
        {
            let (s1, _) = to_out.as_slices();
            let chunk = s1.len().min(buf.len());
            let n = unsafe {
                libc::write(libc::STDOUT_FILENO, s1.as_ptr().cast::<libc::c_void>(), chunk)
            };
            if n > 0 {
                to_out.drain(..n as usize);
            } else if n < 0 {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err != libc::EAGAIN && err != libc::EINTR {
                    return 1;
                }
            }
        }
    }
    0
}
