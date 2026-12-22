//! Sans-I/O RFC 6455 HTTP upgrade + WebSocket framing + strict TLS 1.3 server config
//! (`rustls` + `ring`, zero OpenSSL) for `side2.v2`.

use std::collections::BTreeMap;
use std::fs;
use std::io::BufReader;
use std::os::unix::fs::MetadataExt;
use std::path::Path;
use std::sync::Arc;

use base64::Engine;
use rustls::pki_types::{CertificateDer, PrivateKeyDer};
use rustls::ServerConfig;
use sha1::{Digest, Sha1};
use side2_proto::Problem;

const WS_GUID: &str = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
pub const MAX_WS_HEADER_BYTES: usize = 8 * 1024;
pub const MAX_WS_FRAME_BYTES: usize = 4 * 1024 * 1024;

pub const WS_OP_CONT: u8 = 0x0;
pub const WS_OP_TEXT: u8 = 0x1;
pub const WS_OP_BINARY: u8 = 0x2;
pub const WS_OP_CLOSE: u8 = 0x8;
pub const WS_OP_PING: u8 = 0x9;
pub const WS_OP_PONG: u8 = 0xA;

#[derive(Debug, Clone)]
pub struct HttpUpgradeRequest {
    pub path: String,
    pub headers: BTreeMap<String, String>,
}

pub fn parse_http_upgrade(buf: &[u8]) -> Result<Option<(HttpUpgradeRequest, usize)>, &'static str> {
    let Some(end) = buf.windows(4).position(|w| w == b"\r\n\r\n") else {
        if buf.len() > MAX_WS_HEADER_BYTES {
            return Err("HTTP header too large");
        }
        return Ok(None);
    };
    if end + 4 > MAX_WS_HEADER_BYTES {
        return Err("HTTP header too large");
    }
    let head = std::str::from_utf8(&buf[..end]).map_err(|_| "invalid UTF-8 in HTTP headers")?;
    let mut lines = head.split("\r\n");
    let req_line = lines.next().ok_or("missing request line")?;
    let mut parts = req_line.split_whitespace();
    let method = parts.next().ok_or("missing method")?;
    let path = parts.next().ok_or("missing path")?;
    if method != "GET" {
        return Err("expected GET");
    }
    let mut headers = BTreeMap::new();
    for line in lines {
        if let Some((k, v)) = line.split_once(':') {
            headers.insert(k.trim().to_ascii_lowercase(), v.trim().to_string());
        }
    }
    Ok(Some((
        HttpUpgradeRequest {
            path: path.to_string(),
            headers,
        },
        end + 4,
    )))
}

pub fn ws_accept_key(client_key: &str) -> String {
    let mut hasher = Sha1::new();
    hasher.update(client_key.as_bytes());
    hasher.update(WS_GUID.as_bytes());
    let digest = hasher.finalize();
    base64::engine::general_purpose::STANDARD.encode(digest)
}

pub fn build_http_upgrade_101(client_key: &str, protocol: &str) -> Vec<u8> {
    let accept = ws_accept_key(client_key);
    format!(
        "HTTP/1.1 101 Switching Protocols\r\n\
         Upgrade: websocket\r\n\
         Connection: Upgrade\r\n\
         Sec-WebSocket-Accept: {accept}\r\n\
         Sec-WebSocket-Protocol: {protocol}\r\n\r\n"
    )
    .into_bytes()
}

pub fn build_http_error(status: u16, reason: &str, body: &str) -> Vec<u8> {
    format!(
        "HTTP/1.1 {status} {reason}\r\n\
         Content-Type: text/plain\r\n\
         Content-Length: {}\r\n\
         Connection: close\r\n\r\n{body}",
        body.len()
    )
    .into_bytes()
}

pub fn encode_ws_frame(opcode: u8, payload: &[u8]) -> Vec<u8> {
    let n = payload.len();
    let mut out = Vec::with_capacity(n + 10);
    out.push(0x80 | (opcode & 0x0f));
    if n < 126 {
        out.push(n as u8);
    } else if n < 65536 {
        out.push(126);
        out.extend_from_slice(&(n as u16).to_be_bytes());
    } else {
        out.push(127);
        out.extend_from_slice(&(n as u64).to_be_bytes());
    }
    out.extend_from_slice(payload);
    out
}

pub fn encode_ws_close(code: u16, reason: &str) -> Vec<u8> {
    let mut payload = Vec::with_capacity(2 + reason.len());
    payload.extend_from_slice(&code.to_be_bytes());
    payload.extend_from_slice(reason.as_bytes());
    encode_ws_frame(WS_OP_CLOSE, &payload)
}

#[derive(Debug, Clone)]
pub struct WsFrame {
    pub fin: bool,
    pub opcode: u8,
    pub payload: Vec<u8>,
}

/// Parse one client->server WebSocket frame from `buf`.
/// Per RFC 6455, client frames MUST be masked; rejects unmasked frames.
pub fn decode_ws_client_frame(buf: &[u8]) -> Result<Option<(WsFrame, usize)>, u16> {
    if buf.len() < 2 {
        return Ok(None);
    }
    let b0 = buf[0];
    let b1 = buf[1];
    if (b0 & 0x70) != 0 {
        return Err(1002); // RSV bits non-zero
    }
    let fin = (b0 & 0x80) != 0;
    let opcode = b0 & 0x0f;
    let masked = (b1 & 0x80) != 0;
    if !masked || (opcode >= 8 && (!fin || b1 & 0x7f > 125)) {
        return Err(1002);
    }
    let mut off = 2usize;
    let plen: usize = match b1 & 0x7f {
        n @ 0..=125 => n as usize,
        126 => {
            if buf.len() < off + 2 {
                return Ok(None);
            }
            let v = u16::from_be_bytes([buf[off], buf[off + 1]]) as usize;
            if v < 126 {
                return Err(1002);
            }
            off += 2;
            v
        }
        127 => {
            if buf.len() < off + 8 {
                return Ok(None);
            }
            let v = u64::from_be_bytes([
                buf[off],
                buf[off + 1],
                buf[off + 2],
                buf[off + 3],
                buf[off + 4],
                buf[off + 5],
                buf[off + 6],
                buf[off + 7],
            ]);
            if v < 65536 || v >> 63 != 0 {
                return Err(1002);
            }
            off += 8;
            if v > MAX_WS_FRAME_BYTES as u64 {
                return Err(1009);
            }
            v as usize
        }
        _ => unreachable!(),
    };
    if plen > MAX_WS_FRAME_BYTES {
        return Err(1009);
    }
    if buf.len() < off + 4 + plen {
        return Ok(None);
    }
    let mask = [buf[off], buf[off + 1], buf[off + 2], buf[off + 3]];
    off += 4;
    let mut payload = buf[off..off + plen].to_vec();
    for (i, b) in payload.iter_mut().enumerate() {
        *b ^= mask[i & 3];
    }
    Ok(Some((
        WsFrame {
            fin,
            opcode,
            payload,
        },
        off + plen,
    )))
}

/// Build a strict TLS 1.3-only `rustls::ServerConfig` from PEM cert chain + private key.
/// Rejects symlinks, group/world-readable key files, missing files, or cert/key mismatches
/// without ever leaking key material in error messages.
pub fn build_wss_server_config(
    cert_path: &Path,
    key_path: &Path,
) -> Result<Arc<ServerConfig>, Problem> {
    let key_meta = fs::symlink_metadata(key_path)
        .map_err(|_| Problem::invalid("cannot stat WSS private key"))?;
    if !key_meta.file_type().is_file() {
        return Err(Problem::invalid("WSS private key must be a regular file"));
    }
    if (key_meta.mode() & 0o077) != 0 {
        return Err(Problem::invalid(
            "WSS private key permissions must be 0600 (no group/other access)",
        ));
    }

    let cert_bytes =
        fs::read(cert_path).map_err(|_| Problem::invalid("cannot read WSS certificate"))?;
    let key_bytes =
        fs::read(key_path).map_err(|_| Problem::invalid("cannot read WSS private key"))?;

    let mut cert_reader = BufReader::new(cert_bytes.as_slice());
    let certs: Vec<CertificateDer<'static>> = rustls_pemfile_certs(&mut cert_reader)?;
    if certs.is_empty() {
        return Err(Problem::invalid("WSS certificate file contains no certificates"));
    }

    let key = parse_private_key_pem(&key_bytes)?;

    #[allow(deprecated)]
    let provider = Arc::new(rustls::crypto::ring::default_provider());
    let mut cfg = ServerConfig::builder_with_provider(provider)
        .with_protocol_versions(&[&rustls::version::TLS13])
        .map_err(|_| Problem::invalid("failed to configure TLS 1.3"))?
        .with_no_client_auth()
        .with_single_cert(certs, key)
        .map_err(|_| Problem::invalid("WSS certificate and private key mismatch"))?;
    cfg.send_tls13_tickets = 0;
    Ok(Arc::new(cfg))
}

fn rustls_pemfile_certs(
    reader: &mut BufReader<&[u8]>,
) -> Result<Vec<CertificateDer<'static>>, Problem> {
    use std::io::Read;
    let mut raw = String::new();
    reader
        .read_to_string(&mut raw)
        .map_err(|_| Problem::invalid("invalid WSS certificate PEM"))?;
    let pems = pem::parse_many(&raw).map_err(|_| Problem::invalid("invalid WSS certificate PEM"))?;
    let mut certs = Vec::new();
    for p in pems {
        if p.tag() == "CERTIFICATE" {
            certs.push(CertificateDer::from(p.into_contents()));
        }
    }
    Ok(certs)
}

fn parse_private_key_pem(key_bytes: &[u8]) -> Result<PrivateKeyDer<'static>, Problem> {
    let raw = std::str::from_utf8(key_bytes)
        .map_err(|_| Problem::invalid("invalid WSS private key encoding"))?;
    let parsed =
        pem::parse(raw).map_err(|_| Problem::invalid("invalid WSS private key PEM"))?;
    match parsed.tag() {
        "PRIVATE KEY" => Ok(PrivateKeyDer::Pkcs8(parsed.into_contents().into())),
        "EC PRIVATE KEY" => Ok(PrivateKeyDer::Sec1(parsed.into_contents().into())),
        "RSA PRIVATE KEY" => Ok(PrivateKeyDer::Pkcs1(parsed.into_contents().into())),
        _ => Err(Problem::invalid("unsupported WSS private key type")),
    }
}
