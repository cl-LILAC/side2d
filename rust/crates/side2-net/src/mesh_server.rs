//! Epoll-driven mTLS 1.3 mesh listener (`--mesh-listen <addr:port>`) and pinned
//! mTLS 1.3 client RPCs (`daemon/mesh_server.{hpp,cpp}`).

use std::cell::RefCell;
use std::collections::BTreeMap;
use std::io::{self, Read, Write};
use std::net::{SocketAddr, TcpListener, TcpStream, ToSocketAddrs};
use std::os::fd::{AsRawFd, RawFd};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::Duration;

use base64::Engine as _;
use rustix::event::epoll;
use rustls::{ClientConnection, ServerConnection};
use serde_json::{json, Value};
use side2_core::{
    bundle_to_json, bundle_to_json_string, canonical_signed_manifest_json,
    config_apply_status_name, current_target_arch, current_target_os, hash_file_streaming,
    effective_scopes, format_scopes, is_allowed_config_namespace, log_info, log_warn, AuditEntry,
    AuditLog, HostReleaseCaps, Scope,
    MeshConfigStore, ReleaseCache, ReleaseManifest, ReleaseTrustStore, TrustedReleaseKeys,
    MAX_RELEASE_BINARY_BYTES,
};
use side2_crypto::{
    constant_time_equal, extract_ed25519_spki_from_cert_der, short_fingerprint,
    spki_fingerprint_from_pubkey_pem, HostIdentity, KnownPeersStore, MeshTlsClientConfig,
    MeshTlsServerConfig,
};
use side2_proto::{ErrorCode, Problem};
use side2_vt::{steady_now_ms, wall_now_ms};

use crate::unix_io::{set_nonblock, Epoll};

const MAX_MESH_CLIENTS: usize = 64;
const MAX_MESH_LINE_BYTES: usize = 512 * 1024;
const MAX_MESH_CHUNK_RAW_BYTES: usize = 192 * 1024;
const MESH_CONN_TIMEOUT_MS: u64 = 15_000;

pub fn parse_host_port(addr: &str) -> Option<(String, u16)> {
    if addr.is_empty() {
        return None;
    }
    let (host, port_str) = if let Some(rest) = addr.strip_prefix('[') {
        let close = rest.find(']')?;
        let after = &rest[close + 1..];
        let port_s = after.strip_prefix(':')?;
        (rest[..close].to_string(), port_s)
    } else {
        let colon = addr.rfind(':')?;
        (addr[..colon].to_string(), &addr[colon + 1..])
    };
    if port_str.is_empty() || !port_str.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let port: u16 = port_str.parse().ok()?;
    Some((host, port))
}

fn format_sockaddr(addr: SocketAddr) -> String {
    match addr {
        SocketAddr::V4(v4) => format!("{}:{}", v4.ip(), v4.port()),
        SocketAddr::V6(v6) => format!("[{}]:{}", v6.ip(), v6.port()),
    }
}

#[derive(Debug, Clone)]
pub struct MeshJoinReply {
    pub peer_id: String,
    pub label: String,
    pub fingerprint: String,
    pub pubkey_pem: String,
    pub assigned_peer_id: String,
}

#[derive(Debug, Clone)]
pub struct MeshPingReply {
    pub peer_id: String,
    pub label: String,
    pub fingerprint: String,
}

#[derive(Debug, Clone)]
pub struct MeshReleasePullResult {
    pub has_release: bool,
    pub manifest: Option<ReleaseManifest>,
    pub manifest_json: String,
    pub binary_path: PathBuf,
    pub already_cached: bool,
}

#[derive(Debug, Clone)]
pub struct MeshConfigPushReply {
    pub ok: bool,
    pub status: String,
    pub message: String,
}

#[derive(Debug, Clone)]
pub struct MeshConfigPullReply {
    pub has_bundle: bool,
    pub ns: String,
    pub bundle_json: String,
}

#[derive(Clone, Default)]
pub struct MeshServerStores {
    pub release_cache: Option<Arc<ReleaseCache>>,
    pub release_trust: Option<Arc<ReleaseTrustStore>>,
    pub mesh_config: Option<Arc<MeshConfigStore>>,
    pub default_channel: String,
}

fn check_cancelled(cancel: Option<&AtomicBool>) -> Result<(), Problem> {
    if cancel.map(|c| c.load(Ordering::Relaxed)).unwrap_or(false) {
        return Err(Problem::io("mesh operation cancelled"));
    }
    Ok(())
}

fn connect_tcp_with_timeout(
    addr: &str,
    deadline_ms: u64,
    cancel: Option<&AtomicBool>,
) -> Result<TcpStream, Problem> {
    check_cancelled(cancel)?;
    let (host, port) = parse_host_port(addr).ok_or_else(|| {
        Problem::invalid(format!("invalid mesh address (expected host:port): {addr}"))
    })?;
    if host.is_empty() {
        return Err(Problem::invalid(format!("mesh address missing host: {addr}")));
    }
    let addrs: Vec<SocketAddr> = (host.as_str(), port)
        .to_socket_addrs()
        .map_err(|e| Problem::io(format!("resolve mesh peer '{addr}': {e}")))?
        .collect();
    if addrs.is_empty() {
        return Err(Problem::io(format!("resolve mesh peer '{addr}': no addresses")));
    }

    let mut last_err = "connection failed".to_string();
    for sa in addrs {
        check_cancelled(cancel)?;
        let now = steady_now_ms();
        if now >= deadline_ms {
            return Err(Problem::io("mesh connect timed out"));
        }
        let rem = Duration::from_millis((deadline_ms - now).min(5000));
        match TcpStream::connect_timeout(&sa, rem) {
            Ok(s) => {
                let _ = s.set_nodelay(true);
                return Ok(s);
            }
            Err(e) => last_err = e.to_string(),
        }
    }
    Err(Problem::io(format!("connect to mesh peer '{addr}': {last_err}")))
}

struct PinnedMeshClient {
    tcp: TcpStream,
    conn: ClientConnection,
    peer_pub: String,
    rx_buf: Vec<u8>,
    cancel: Option<Arc<AtomicBool>>,
}

impl PinnedMeshClient {
    fn connect(
        identity: &HostIdentity,
        addr: &str,
        expected_fingerprint: &str,
        timeout_ms: u64,
        cancel: Option<Arc<AtomicBool>>,
    ) -> Result<Self, Problem> {
        if expected_fingerprint.len() != 64 {
            return Err(Problem::invalid(
                "expected 64-char hex fingerprint for mesh peer",
            ));
        }
        let deadline = steady_now_ms().saturating_add(timeout_ms.max(500));
        let mut tcp = connect_tcp_with_timeout(addr, deadline, cancel.as_deref())?;
        let io_timeout = Duration::from_millis(200);
        let _ = tcp.set_read_timeout(Some(io_timeout));
        let _ = tcp.set_write_timeout(Some(io_timeout));

        let expected = expected_fingerprint.to_string();
        let tls_cfg = MeshTlsClientConfig::new(
            identity,
            Arc::new(move |fp, _| constant_time_equal(fp.as_bytes(), expected.as_bytes())),
        )?;
        let mut conn = tls_cfg.new_connection()?;

        while conn.is_handshaking() {
            check_cancelled(cancel.as_deref())?;
            if steady_now_ms() >= deadline {
                return Err(Problem::io("mTLS handshake timed out"));
            }
            match conn.complete_io(&mut tcp) {
                Ok(_) => {}
                Err(e)
                    if matches!(
                        e.kind(),
                        io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut | io::ErrorKind::Interrupted
                    ) =>
                {
                    continue;
                }
                Err(e) => {
                    return Err(Problem::invalid(format!(
                        "mTLS handshake failed (pin mismatch or rejected): {e}"
                    )));
                }
            }
        }

        let certs = conn
            .peer_certificates()
            .filter(|c| !c.is_empty())
            .ok_or_else(|| Problem::invalid("missing peer certificate after handshake"))?;
        let (peer_fp, peer_pub) = extract_ed25519_spki_from_cert_der(certs[0].as_ref())?;
        if !constant_time_equal(peer_fp.as_bytes(), expected_fingerprint.as_bytes()) {
            return Err(Problem::invalid(
                "mTLS peer fingerprint mismatch after handshake",
            ));
        }

        Ok(Self {
            tcp,
            conn,
            peer_pub,
            rx_buf: Vec::new(),
            cancel,
        })
    }

    fn rpc(&mut self, request: &Value, timeout_ms: u64) -> Result<Value, Problem> {
        let deadline = steady_now_ms().saturating_add(timeout_ms.max(500));
        let mut line = request.to_string();
        line.push('\n');
        let bytes = line.as_bytes();
        let mut sent = 0usize;

        while sent < bytes.len() {
            check_cancelled(self.cancel.as_deref())?;
            if steady_now_ms() >= deadline {
                return Err(Problem::io("mTLS write timed out"));
            }
            let mut stream = rustls::Stream::new(&mut self.conn, &mut self.tcp);
            match stream.write(&bytes[sent..]) {
                Ok(n) if n > 0 => sent += n,
                Ok(_) => return Err(Problem::io("mTLS write closed")),
                Err(e)
                    if matches!(
                        e.kind(),
                        io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut | io::ErrorKind::Interrupted
                    ) =>
                {
                    continue;
                }
                Err(e) => return Err(Problem::io(format!("mTLS write failed: {e}"))),
            }
        }
        loop {
            check_cancelled(self.cancel.as_deref())?;
            if steady_now_ms() >= deadline {
                return Err(Problem::io("mTLS flush timed out"));
            }
            let mut stream = rustls::Stream::new(&mut self.conn, &mut self.tcp);
            match stream.flush() {
                Ok(()) => break,
                Err(e)
                    if matches!(
                        e.kind(),
                        io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut | io::ErrorKind::Interrupted
                    ) =>
                {
                    continue;
                }
                Err(e) => return Err(Problem::io(format!("mTLS flush failed: {e}"))),
            }
        }

        let mut buf = [0u8; 8192];
        while !self.rx_buf.contains(&b'\n') {
            check_cancelled(self.cancel.as_deref())?;
            if steady_now_ms() >= deadline {
                return Err(Problem::io("mTLS read timed out"));
            }
            let mut stream = rustls::Stream::new(&mut self.conn, &mut self.tcp);
            match stream.read(&mut buf) {
                Ok(0) => break,
                Ok(n) => {
                    if self.rx_buf.len() + n > MAX_MESH_LINE_BYTES {
                        return Err(Problem::limit("mesh reply exceeded size limit"));
                    }
                    self.rx_buf.extend_from_slice(&buf[..n]);
                }
                Err(e)
                    if matches!(
                        e.kind(),
                        io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut | io::ErrorKind::Interrupted
                    ) =>
                {
                    continue;
                }
                Err(e) => return Err(Problem::io(format!("mTLS read failed: {e}"))),
            }
        }

        let line_bytes = if let Some(nl) = self.rx_buf.iter().position(|&b| b == b'\n') {
            let mut out = self.rx_buf.drain(..=nl).collect::<Vec<u8>>();
            out.pop();
            out
        } else {
            std::mem::take(&mut self.rx_buf)
        };
        let resp_str = String::from_utf8_lossy(&line_bytes)
            .trim_end_matches('\r')
            .to_string();
        if resp_str.is_empty() {
            return Err(Problem::io("empty reply from mesh peer"));
        }
        let val: Value = serde_json::from_str(&resp_str)
            .map_err(|_| Problem::invalid("malformed JSON reply from mesh peer"))?;
        if !val.is_object() {
            return Err(Problem::invalid("malformed JSON reply from mesh peer"));
        }
        Ok(val)
    }
}

#[allow(clippy::too_many_arguments)]
pub fn mesh_client_join(
    identity: &HostIdentity,
    addr: &str,
    expected_fingerprint: &str,
    invite_id: &str,
    secret: &str,
    joiner_label: &str,
    joiner_endpoints: &[String],
    timeout_ms: u64,
    cancel: Option<Arc<AtomicBool>>,
) -> Result<MeshJoinReply, Problem> {
    let mut cli =
        PinnedMeshClient::connect(identity, addr, expected_fingerprint, timeout_ms, cancel)?;
    let req = json!({
        "type": "mesh.join",
        "invite_id": invite_id,
        "secret": secret,
        "label": joiner_label,
        "endpoints": joiner_endpoints,
    });
    let reply = cli.rpc(&req, timeout_ms)?;
    if !reply.get("ok").and_then(|v| v.as_bool()).unwrap_or(false) {
        let err = reply
            .get("error")
            .and_then(|v| v.as_str())
            .unwrap_or("mesh join rejected");
        return Err(Problem::invalid(err));
    }
    let reply_pub = reply
        .get("pubkey_pem")
        .and_then(|v| v.as_str())
        .unwrap_or("");
    let effective_pub = if reply_pub.is_empty() {
        cli.peer_pub.clone()
    } else {
        reply_pub.to_string()
    };
    let computed_fp = spki_fingerprint_from_pubkey_pem(&effective_pub)?;
    if !constant_time_equal(computed_fp.as_bytes(), expected_fingerprint.as_bytes()) {
        return Err(Problem::invalid(
            "mesh join reply pubkey does not match pinned fingerprint",
        ));
    }
    let peer_id = reply
        .get("peer_id")
        .and_then(|v| v.as_str())
        .map(String::from)
        .unwrap_or_else(|| format!("peer-{}", short_fingerprint(&computed_fp)));
    let label = reply
        .get("label")
        .and_then(|v| v.as_str())
        .map(String::from)
        .unwrap_or_else(|| peer_id.clone());
    let assigned_peer_id = reply
        .get("assigned_peer_id")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_string();
    Ok(MeshJoinReply {
        peer_id,
        label,
        fingerprint: computed_fp,
        pubkey_pem: effective_pub,
        assigned_peer_id,
    })
}

pub fn mesh_client_ping(
    identity: &HostIdentity,
    addr: &str,
    expected_fingerprint: &str,
    timeout_ms: u64,
    cancel: Option<Arc<AtomicBool>>,
) -> Result<MeshPingReply, Problem> {
    let mut cli =
        PinnedMeshClient::connect(identity, addr, expected_fingerprint, timeout_ms, cancel)?;
    let reply = cli.rpc(&json!({"type": "mesh.ping"}), timeout_ms)?;
    if !reply.get("ok").and_then(|v| v.as_bool()).unwrap_or(false) {
        let err = reply
            .get("error")
            .and_then(|v| v.as_str())
            .unwrap_or("mesh ping rejected");
        return Err(Problem::invalid(err));
    }
    let peer_id = reply
        .get("peer_id")
        .and_then(|v| v.as_str())
        .map(String::from)
        .unwrap_or_else(|| format!("peer-{}", short_fingerprint(expected_fingerprint)));
    let label = reply
        .get("label")
        .and_then(|v| v.as_str())
        .map(String::from)
        .unwrap_or_else(|| peer_id.clone());
    let fingerprint = reply
        .get("fingerprint")
        .and_then(|v| v.as_str())
        .map(String::from)
        .unwrap_or_else(|| expected_fingerprint.to_string());
    Ok(MeshPingReply {
        peer_id,
        label,
        fingerprint,
    })
}

#[allow(clippy::too_many_arguments)]
pub fn mesh_client_pull_release(
    identity: &HostIdentity,
    addr: &str,
    expected_fingerprint: &str,
    channel: &str,
    host_caps: &HostReleaseCaps,
    trusted_keys: &TrustedReleaseKeys,
    trust_store: &ReleaseTrustStore,
    release_cache: &ReleaseCache,
    wall_ms: u64,
    allow_same_seq: bool,
    timeout_ms: u64,
    cancel: Option<Arc<AtomicBool>>,
) -> Result<MeshReleasePullResult, Problem> {
    let mut cli = PinnedMeshClient::connect(
        identity,
        addr,
        expected_fingerprint,
        timeout_ms,
        cancel.clone(),
    )?;
    let latest_req = json!({
        "type": "release.latest",
        "channel": channel,
        "target_os": host_caps.target_os,
        "target_arch": host_caps.target_arch,
        "keep_alive": true,
    });
    let latest = cli.rpc(&latest_req, timeout_ms)?;
    if !latest.get("ok").and_then(|v| v.as_bool()).unwrap_or(false) {
        let err = latest
            .get("error")
            .and_then(|v| v.as_str())
            .unwrap_or("release.latest rejected");
        return Err(Problem::invalid(err));
    }
    if !latest
        .get("has_release")
        .and_then(|v| v.as_bool())
        .unwrap_or(false)
    {
        return Ok(MeshReleasePullResult {
            has_release: false,
            manifest: None,
            manifest_json: String::new(),
            binary_path: PathBuf::new(),
            already_cached: false,
        });
    }

    let manifest_json = if let Some(s) = latest.get("manifest_json").and_then(|v| v.as_str()) {
        s.to_string()
    } else if let Some(m) = latest.get("manifest").filter(|v| v.is_object()) {
        m.to_string()
    } else {
        return Err(Problem::invalid("release.latest missing manifest payload"));
    };

    let vr = trust_store.verify_manifest(
        &manifest_json,
        trusted_keys,
        host_caps,
        wall_ms,
        allow_same_seq,
    );
    if !vr.ok || vr.manifest.is_none() {
        return Err(Problem::invalid(if vr.error.is_empty() {
            "release manifest verification failed".into()
        } else {
            vr.error
        }));
    }
    let manifest = vr.manifest.unwrap();
    if manifest.channel != channel {
        return Err(Problem::invalid(format!(
            "peer returned release for wrong channel: {}",
            manifest.channel
        )));
    }

    if let Some(cached) = release_cache.get(&manifest.sha256) {
        if let Ok(dig) = hash_file_streaming(&cached.binary_path, MAX_RELEASE_BINARY_BYTES) {
            if dig.size == manifest.size
                && dig.sha256_hex == manifest.sha256
                && canonical_signed_manifest_json(&cached.manifest)
                    == canonical_signed_manifest_json(&manifest)
            {
                return Ok(MeshReleasePullResult {
                    has_release: true,
                    manifest_json: canonical_signed_manifest_json(&manifest),
                    manifest: Some(manifest),
                    binary_path: cached.binary_path,
                    already_cached: true,
                });
            }
        }
    }

    release_cache.begin_download(&manifest.sha256, manifest.size)?;
    let pull_res = (|| -> Result<MeshReleasePullResult, Problem> {
        let mut offset = 0u64;
        while offset < manifest.size {
            let req_len = (manifest.size - offset).min(MAX_MESH_CHUNK_RAW_BYTES as u64) as usize;
            let more_after = offset + (req_len as u64) < manifest.size;
            let chunk_req = json!({
                "type": "release.chunk",
                "sha256": manifest.sha256,
                "offset": offset,
                "max_bytes": req_len,
                "keep_alive": more_after,
            });
            let rep = cli.rpc(&chunk_req, timeout_ms)?;
            if !rep.get("ok").and_then(|v| v.as_bool()).unwrap_or(false) {
                let err = rep
                    .get("error")
                    .and_then(|v| v.as_str())
                    .unwrap_or("release.chunk failed");
                return Err(Problem::io(err));
            }
            let b64 = rep
                .get("data_b64")
                .and_then(|v| v.as_str())
                .ok_or_else(|| Problem::invalid("release.chunk missing data_b64 field"))?;
            let decoded = base64::engine::general_purpose::STANDARD
                .decode(b64)
                .map_err(|_| Problem::invalid("release.chunk invalid base64 payload"))?;
            if decoded.is_empty()
                || decoded.len() > MAX_MESH_CHUNK_RAW_BYTES
                || offset + (decoded.len() as u64) > manifest.size
            {
                return Err(Problem::invalid("release.chunk unexpected chunk length"));
            }
            release_cache.write_chunk(&manifest.sha256, offset, &decoded)?;
            offset += decoded.len() as u64;
        }
        check_cancelled(cancel.as_deref())?;
        let finalized = release_cache.finalize_download(
            &manifest.sha256,
            manifest.size,
            &manifest_json,
            trusted_keys,
            host_caps,
            wall_ms,
            Some(trust_store),
            allow_same_seq,
            true,
        )?;
        let cached = release_cache
            .get(&finalized.sha256)
            .ok_or_else(|| Problem::io("finalized release missing from ReleaseCache"))?;
        Ok(MeshReleasePullResult {
            has_release: true,
            manifest_json: canonical_signed_manifest_json(&finalized),
            manifest: Some(finalized),
            binary_path: cached.binary_path,
            already_cached: false,
        })
    })();

    if pull_res.is_err() {
        release_cache.abort_download(&manifest.sha256);
    }
    pull_res
}

pub fn mesh_client_announce_release(
    identity: &HostIdentity,
    addr: &str,
    expected_fingerprint: &str,
    manifest_json: &str,
    timeout_ms: u64,
    cancel: Option<Arc<AtomicBool>>,
) -> bool {
    let Ok(mut cli) =
        PinnedMeshClient::connect(identity, addr, expected_fingerprint, timeout_ms, cancel)
    else {
        return false;
    };
    let mut req = json!({
        "type": "release.announce",
        "manifest_json": manifest_json,
    });
    if let Ok(parsed) = serde_json::from_str::<Value>(manifest_json) {
        if parsed.is_object() {
            req["manifest"] = parsed;
        }
    }
    cli.rpc(&req, timeout_ms)
        .ok()
        .and_then(|r| r.get("ok").and_then(|v| v.as_bool()))
        .unwrap_or(false)
}

pub fn mesh_client_push_config(
    identity: &HostIdentity,
    addr: &str,
    expected_fingerprint: &str,
    bundle_json: &str,
    timeout_ms: u64,
) -> Result<MeshConfigPushReply, Problem> {
    let mut cli = PinnedMeshClient::connect(identity, addr, expected_fingerprint, timeout_ms, None)?;
    let mut req = json!({
        "type": "config.sync",
        "bundle_json": bundle_json,
    });
    if let Ok(parsed) = serde_json::from_str::<Value>(bundle_json) {
        if parsed.is_object() {
            req["bundle"] = parsed;
        }
    }
    let reply = cli.rpc(&req, timeout_ms)?;
    let ok = reply.get("ok").and_then(|v| v.as_bool()).unwrap_or(false);
    let status = reply
        .get("status")
        .and_then(|v| v.as_str())
        .map(String::from)
        .unwrap_or_else(|| if ok { "applied".into() } else { "error".into() });
    let message = reply
        .get("message")
        .or_else(|| reply.get("error"))
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_string();
    Ok(MeshConfigPushReply {
        ok,
        status,
        message,
    })
}

pub fn mesh_client_pull_config(
    identity: &HostIdentity,
    addr: &str,
    expected_fingerprint: &str,
    ns: &str,
    timeout_ms: u64,
    cancel: Option<Arc<AtomicBool>>,
) -> Result<MeshConfigPullReply, Problem> {
    let mut cli =
        PinnedMeshClient::connect(identity, addr, expected_fingerprint, timeout_ms, cancel)?;
    let req = json!({
        "type": "config.latest",
        "namespace": ns,
    });
    let reply = cli.rpc(&req, timeout_ms)?;
    if !reply.get("ok").and_then(|v| v.as_bool()).unwrap_or(false) {
        let err = reply
            .get("error")
            .and_then(|v| v.as_str())
            .unwrap_or("config.latest rejected");
        return Err(Problem::invalid(err));
    }
    let has_bundle = reply
        .get("has_bundle")
        .and_then(|v| v.as_bool())
        .unwrap_or(false);
    let bundle_json = if has_bundle {
        if let Some(s) = reply.get("bundle_json").and_then(|v| v.as_str()) {
            s.to_string()
        } else if let Some(b) = reply.get("bundle").filter(|v| v.is_object()) {
            b.to_string()
        } else {
            return Err(Problem::invalid("config.latest missing bundle payload"));
        }
    } else {
        String::new()
    };
    Ok(MeshConfigPullReply {
        has_bundle,
        ns: ns.to_string(),
        bundle_json,
    })
}

// ---------------------------------------------------------------------------
// Epoll-driven non-blocking mTLS 1.3 MeshServer
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ConnState {
    Handshaking,
    Reading,
    Writing,
    Closing,
}

struct MeshConn {
    tcp: TcpStream,
    tls: ServerConnection,
    state: ConnState,
    deadline_ms: u64,
    peer_fp: String,
    peer_pub: String,
    rx_plain: Vec<u8>,
    tx_plain: Vec<u8>,
    tx_plain_off: usize,
    keep_alive: bool,
    drop: bool,
}

pub struct MeshServer {
    bound_addr: String,
    listener: TcpListener,
    tls_cfg: MeshTlsServerConfig,
    identity: HostIdentity,
    known_peers: Arc<KnownPeersStore>,
    local_label: String,
    stores: MeshServerStores,
    conns: BTreeMap<RawFd, MeshConn>,
    /// When each (peer, request) pair was last reported as outside the
    /// scopes of the peer's pin.
    scope_gaps: RefCell<BTreeMap<(String, String), u64>>,
}

/// How often one peer's use of one request beyond its pin is reported.
const SCOPE_GAP_REPORT_INTERVAL_MS: u64 = 24 * 60 * 60 * 1000;
const SCOPE_GAP_ENTRIES_MAX: usize = 1024;

/// The scope a pinned peer's request falls under. A pin records the scopes
/// its invite granted, and nothing has ever checked them: every pinned peer
/// can make every request. This is the mapping a check would use.
fn mesh_request_scope(req_type: &str) -> u64 {
    match req_type {
        "release.latest" | "release.announce" | "release.chunk" => Scope::FLEET_READ,
        "config.latest" => Scope::CONFIG_READ,
        "config.sync" => Scope::CONFIG_WRITE,
        _ => Scope::NONE,
    }
}

impl MeshServer {
    pub fn start(
        ep: &Epoll,
        listen_addr: &str,
        identity: HostIdentity,
        known_peers: Arc<KnownPeersStore>,
        local_label: String,
        stores: MeshServerStores,
    ) -> Result<Self, Problem> {
        let (host, port) = parse_host_port(listen_addr).ok_or_else(|| {
            Problem::invalid(format!(
                "invalid listen address (expected host:port): {listen_addr}"
            ))
        })?;
        let bind_host = if host.is_empty() { "0.0.0.0" } else { &host };
        let listener = TcpListener::bind((bind_host, port))
            .map_err(|e| Problem::io(format!("failed to bind '{listen_addr}': {e}")))?;
        set_nonblock(listener.as_raw_fd())?;
        let bound_addr = listener
            .local_addr()
            .map(format_sockaddr)
            .unwrap_or_else(|_| listen_addr.to_string());

        let tls_cfg = MeshTlsServerConfig::new(
            &identity,
            Arc::new(|fp, pub_pem| fp.len() == 64 && !pub_pem.is_empty()),
        )?;
        ep.add(listener.as_raw_fd(), epoll::EventFlags::IN)?;
        log_info(
            "mesh",
            &format!(
                "mTLS 1.3 mesh listener active on {bound_addr} (fp={})",
                identity.short_id()
            ),
        );

        Ok(Self {
            bound_addr,
            listener,
            tls_cfg,
            identity,
            known_peers,
            local_label,
            stores,
            conns: BTreeMap::new(),
            scope_gaps: RefCell::new(BTreeMap::new()),
        })
    }

    pub fn stop(&mut self, ep: &Epoll) {
        for &fd in self.conns.keys() {
            ep.delete(fd);
        }
        self.conns.clear();
        ep.delete(self.listener.as_raw_fd());
    }

    pub fn listen_address(&self) -> &str {
        &self.bound_addr
    }

    pub fn owns_fd(&self, fd: RawFd) -> bool {
        fd == self.listener.as_raw_fd() || self.conns.contains_key(&fd)
    }

    pub fn handle_fd(
        &mut self,
        ep: &Epoll,
        fd: RawFd,
        flags: epoll::EventFlags,
        audit_log: &mut AuditLog,
    ) {
        if fd == self.listener.as_raw_fd() {
            self.accept_clients(ep, audit_log);
            return;
        }
        if !self.conns.contains_key(&fd) {
            return;
        }
        if flags.contains(epoll::EventFlags::HUP) || flags.contains(epoll::EventFlags::ERR) {
            if let Some(c) = self.conns.get_mut(&fd) {
                c.drop = true;
            }
        } else {
            self.drive_conn(ep, fd, audit_log);
        }
        self.cleanup_dropped(ep);
    }

    pub fn tick(&mut self, ep: &Epoll, now_ms: u64) {
        for c in self.conns.values_mut() {
            if now_ms >= c.deadline_ms {
                c.drop = true;
            }
        }
        self.cleanup_dropped(ep);
    }

    pub fn next_timeout_ms(&self, now_ms: u64) -> Option<u64> {
        let mut best: Option<u64> = None;
        for c in self.conns.values() {
            let rem = if now_ms >= c.deadline_ms {
                1
            } else {
                (c.deadline_ms - now_ms).min(5000)
            };
            best = Some(best.map_or(rem, |b| b.min(rem)));
        }
        best
    }

    fn accept_clients(&mut self, ep: &Epoll, audit_log: &mut AuditLog) {
        let now = steady_now_ms();
        for _ in 0..32 {
            let (tcp, _) = match self.listener.accept() {
                Ok(pair) => pair,
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => {
                    ep.accept_error(self.listener.as_raw_fd(), "mesh accept", e);
                    break;
                }
            };
            if self.conns.len() >= MAX_MESH_CLIENTS {
                continue;
            }
            if set_nonblock(tcp.as_raw_fd()).is_err() {
                continue;
            }
            let _ = tcp.set_nodelay(true);
            let Ok(tls) = self.tls_cfg.new_connection() else {
                log_warn("mesh", "TLS setup failed");
                continue;
            };
            let fd = tcp.as_raw_fd();
            if ep
                .add(fd, epoll::EventFlags::IN | epoll::EventFlags::RDHUP)
                .is_err()
            {
                continue;
            }
            self.conns.insert(
                fd,
                MeshConn {
                    tcp,
                    tls,
                    state: ConnState::Handshaking,
                    deadline_ms: now.saturating_add(MESH_CONN_TIMEOUT_MS),
                    peer_fp: String::new(),
                    peer_pub: String::new(),
                    rx_plain: Vec::new(),
                    tx_plain: Vec::new(),
                    tx_plain_off: 0,
                    keep_alive: false,
                    drop: false,
                },
            );
            self.drive_conn(ep, fd, audit_log);
            self.cleanup_dropped(ep);
        }
    }

    fn cleanup_dropped(&mut self, ep: &Epoll) {
        let dead: Vec<RawFd> = self
            .conns
            .iter()
            .filter(|(_, c)| c.drop)
            .map(|(&fd, _)| fd)
            .collect();
        for fd in dead {
            ep.delete(fd);
            self.conns.remove(&fd);
        }
    }

    /// Report, without refusing anything, a request the peer's pin does not
    /// cover. Whether pins can be enforced without breaking a working mesh
    /// depends on what these reports show.
    fn observe_scope_gap(
        &self,
        audit_log: &mut AuditLog,
        peer_fp: &str,
        req_type: &str,
        peer_id: &str,
        allowed_scopes: u64,
    ) {
        let needed = mesh_request_scope(req_type);
        if needed == Scope::NONE || effective_scopes(allowed_scopes) & needed == needed {
            return;
        }
        let now = wall_now_ms();
        {
            let mut seen = self.scope_gaps.borrow_mut();
            let key = (peer_id.to_string(), req_type.to_string());
            if let Some(last) = seen.get(&key) {
                if now.saturating_sub(*last) < SCOPE_GAP_REPORT_INTERVAL_MS {
                    return;
                }
            }
            if seen.len() >= SCOPE_GAP_ENTRIES_MAX {
                seen.clear();
            }
            seen.insert(key, now);
        }
        log_warn(
            "mesh",
            &format!(
                "peer {peer_id} made {req_type}, which its pin does not cover (needs {}, pin has {}); allowed, pins are not enforced",
                format_scopes(needed),
                format_scopes(allowed_scopes),
            ),
        );
        self.record_audit(
            audit_log,
            peer_fp,
            "mesh.scope_observed",
            &format!("peer:{peer_id} {req_type}"),
            "allow",
            &format!("pin_lacks={}", format_scopes(needed)),
        );
    }

    fn record_audit(
        &self,
        audit_log: &mut AuditLog,
        peer_fp: &str,
        op: &str,
        target: &str,
        decision: &str,
        outcome: &str,
    ) {
        let _ = audit_log.record(&AuditEntry {
            ts_ms: wall_now_ms(),
            principal: if peer_fp.is_empty() {
                "mesh:unknown".into()
            } else {
                format!("peer:{}", short_fingerprint(peer_fp))
            },
            token_id: String::new(),
            host: if self.local_label.is_empty() {
                "local".into()
            } else {
                self.local_label.clone()
            },
            op: op.to_string(),
            scope: "admin:mesh".into(),
            target: target.to_string(),
            decision: decision.to_string(),
            outcome: outcome.to_string(),
    bytes: 0,
        });
    }

    fn pump_tls_io(c: &mut MeshConn) -> bool {
        // Flush any pending TLS encrypted output to the non-blocking socket.
        while c.tls.wants_write() {
            match c.tls.write_tls(&mut c.tcp) {
                Ok(0) => return false,
                Ok(_) => {}
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(_) => return false,
            }
        }
        // Read encrypted bytes from socket into rustls.
        if c.tls.wants_read() {
            match c.tls.read_tls(&mut c.tcp) {
                Ok(0) => {
                    // Peer closed TCP stream.
                    let _ = c.tls.process_new_packets();
                    if c.state == ConnState::Handshaking {
                        return false;
                    }
                }
                Ok(_) => {
                    if let Err(e) = c.tls.process_new_packets() {
                        log_warn("mesh", &format!("mTLS handshake/packet error: {e}"));
                        return false;
                    }
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {}
                Err(e) if e.kind() == io::ErrorKind::Interrupted => {}
                Err(_) => return false,
            }
        }
        // Flush any response packets generated by process_new_packets().
        while c.tls.wants_write() {
            match c.tls.write_tls(&mut c.tcp) {
                Ok(0) => return false,
                Ok(_) => {}
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(_) => return false,
            }
        }
        true
    }

    fn drive_conn(&mut self, ep: &Epoll, fd: RawFd, audit_log: &mut AuditLog) {
        loop {
            let request_to_handle: Option<(String, String, String)> = {
                let Some(c) = self.conns.get_mut(&fd) else {
                    return;
                };
                if c.drop {
                    return;
                }
                if !Self::pump_tls_io(c) {
                    c.drop = true;
                    return;
                }

                match c.state {
                    ConnState::Handshaking => {
                        if !c.tls.is_handshaking() {
                            let ok = c
                                .tls
                                .peer_certificates()
                                .and_then(|certs| certs.first())
                                .and_then(|cert| {
                                    extract_ed25519_spki_from_cert_der(cert.as_ref()).ok()
                                });
                            let Some((fp, pub_pem)) = ok else {
                                c.drop = true;
                                return;
                            };
                            c.peer_fp = fp;
                            c.peer_pub = pub_pem;
                            c.state = ConnState::Reading;
                            continue;
                        }
                        break;
                    }
                    ConnState::Reading => {
                        // Drain plaintext from rustls into rx_plain.
                        let mut buf = [0u8; 8192];
                        loop {
                            match c.tls.reader().read(&mut buf) {
                                Ok(0) => break,
                                Ok(n) => {
                                    if c.rx_plain.len() + n > MAX_MESH_LINE_BYTES {
                                        c.drop = true;
                                        return;
                                    }
                                    c.rx_plain.extend_from_slice(&buf[..n]);
                                }
                                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                                Err(_) => {
                                    c.drop = true;
                                    return;
                                }
                            }
                        }
                        if let Some(nl) = c.rx_plain.iter().position(|&b| b == b'\n') {
                            let mut line = c.rx_plain.drain(..=nl).collect::<Vec<u8>>();
                            line.pop();
                            let s = String::from_utf8_lossy(&line)
                                .trim_end_matches('\r')
                                .to_string();
                            Some((s, c.peer_fp.clone(), c.peer_pub.clone()))
                        } else {
                            break;
                        }
                    }
                    ConnState::Writing => {
                        if c.tx_plain_off < c.tx_plain.len() {
                            match c.tls.writer().write(&c.tx_plain[c.tx_plain_off..]) {
                                Ok(n) if n > 0 => c.tx_plain_off += n,
                                Ok(_) => {}
                                Err(_) => {
                                    c.drop = true;
                                    return;
                                }
                            }
                            if !Self::pump_tls_io(c) {
                                c.drop = true;
                                return;
                            }
                        }
                        if c.tx_plain_off >= c.tx_plain.len() && !c.tls.wants_write() {
                            if c.keep_alive {
                                c.tx_plain.clear();
                                c.tx_plain_off = 0;
                                c.keep_alive = false;
                                c.deadline_ms = steady_now_ms().saturating_add(MESH_CONN_TIMEOUT_MS);
                                c.state = ConnState::Reading;
                                continue;
                            }
                            c.tls.send_close_notify();
                            let _ = Self::pump_tls_io(c);
                            c.state = ConnState::Closing;
                            c.drop = true;
                            return;
                        }
                        break;
                    }
                    ConnState::Closing => {
                        c.drop = true;
                        return;
                    }
                }
            };

            if let Some((line, peer_fp, peer_pub)) = request_to_handle {
                let (reply, keep_alive) =
                    self.dispatch_request_line(&line, &peer_fp, &peer_pub, audit_log);
                if let Some(c) = self.conns.get_mut(&fd) {
                    let mut out = reply.to_string();
                    out.push('\n');
                    c.tx_plain = out.into_bytes();
                    c.tx_plain_off = 0;
                    c.keep_alive = keep_alive;
                    c.state = ConnState::Writing;
                }
                continue;
            }
        }

        if let Some(c) = self.conns.get(&fd) {
            if !c.drop {
                let mut ev = epoll::EventFlags::RDHUP;
                if c.tls.wants_write() || c.state == ConnState::Writing {
                    ev |= epoll::EventFlags::OUT;
                } else {
                    ev |= epoll::EventFlags::IN;
                }
                let _ = ep.modify(fd, ev);
            }
        }
    }

    fn dispatch_request_line(
        &self,
        line: &str,
        peer_fp: &str,
        peer_pub: &str,
        audit_log: &mut AuditLog,
    ) -> (Value, bool) {
        let req: Value = match serde_json::from_str::<Value>(line) {
            Ok(v) if v.is_object() => v,
            _ => {
                self.record_audit(audit_log, peer_fp, "mesh.rpc", "malformed", "deny", "invalid");
                return (json!({"ok": false, "error": "malformed mesh request"}), false);
            }
        };
        let Some(req_type) = req.get("type").and_then(|v| v.as_str()) else {
            self.record_audit(audit_log, peer_fp, "mesh.rpc", "malformed", "deny", "invalid");
            return (json!({"ok": false, "error": "malformed mesh request"}), false);
        };

        if let Some(ka) = req.get("keep_alive") {
            if !ka.is_boolean() {
                return (json!({"ok": false, "error": "invalid mesh request fields"}), false);
            }
        }
        let mut keep_alive = req
            .get("keep_alive")
            .and_then(|v| v.as_bool())
            .unwrap_or(false);
        let my_label = if self.local_label.is_empty() {
            "local".to_string()
        } else {
            self.local_label.clone()
        };
        let my_peer_id = format!("peer-{}", self.identity.short_id());

        if req_type == "mesh.join" {
            let (Some(invite_id), Some(secret)) = (
                req.get("invite_id").and_then(|v| v.as_str()),
                req.get("secret").and_then(|v| v.as_str()),
            ) else {
                return (json!({"ok": false, "error": "invalid mesh request fields"}), false);
            };
            if let Some(l) = req.get("label") {
                if !l.is_string() {
                    return (json!({"ok": false, "error": "invalid mesh request fields"}), false);
                }
            }
            let joiner_label = req.get("label").and_then(|v| v.as_str()).unwrap_or("");
            let endpoints: Vec<String> = req
                .get("endpoints")
                .and_then(|v| v.as_array())
                .map(|a| {
                    a.iter()
                        .filter_map(|el| el.as_str().map(String::from))
                        .collect()
                })
                .unwrap_or_default();

            match self.known_peers.consume_invite(
                invite_id,
                secret,
                peer_pub,
                joiner_label,
                &endpoints,
                wall_now_ms(),
            ) {
                Ok(pinned) => {
                    self.record_audit(
                        audit_log,
                        peer_fp,
                        "mesh.join",
                        &format!("peer:{}", pinned.peer_id),
                        "allow",
                        "ok",
                    );
                    return (
                        json!({
                            "ok": true,
                            "peer_id": my_peer_id,
                            "label": my_label,
                            "fingerprint": self.identity.fingerprint_hex,
                            "pubkey_pem": self.identity.public_key_pem,
                            "assigned_peer_id": pinned.peer_id,
                        }),
                        false,
                    );
                }
                Err(e) => {
                    self.record_audit(
                        audit_log,
                        peer_fp,
                        "mesh.join",
                        &format!("invite:{invite_id}"),
                        "deny",
                        "rejected",
                    );
                    return (json!({"ok": false, "error": e.message}), false);
                }
            }
        }

        // All non-join mesh RPCs require an active pinned peer.
        let Some(active) = self.known_peers.find_active_peer_by_fingerprint(peer_fp) else {
            self.record_audit(
                audit_log,
                peer_fp,
                req_type,
                &format!("peer:{}", short_fingerprint(peer_fp)),
                "deny",
                "unpinned_or_revoked",
            );
            return (json!({"ok": false, "error": "peer not pinned or revoked"}), false);
        };

        self.observe_scope_gap(audit_log, peer_fp, req_type, &active.peer_id, active.allowed_scopes);

        if req_type == "mesh.ping" {
            return (
                json!({
                    "ok": true,
                    "peer_id": my_peer_id,
                    "label": my_label,
                    "fingerprint": self.identity.fingerprint_hex,
                    "caller_peer_id": active.peer_id,
                }),
                keep_alive,
            );
        }

        if req_type == "release.latest" || req_type == "release.announce" {
            if req_type == "release.announce"
                && (req.get("manifest").is_some() || req.get("manifest_json").is_some())
            {
                log_info(
                    "mesh",
                    &format!("received release.announce from pinned peer {}", active.peer_id),
                );
                self.record_audit(
                    audit_log,
                    peer_fp,
                    "release.announce",
                    &format!("peer:{}", active.peer_id),
                    "allow",
                    "ok",
                );
            }
            let default_ch = if self.stores.default_channel.is_empty() {
                "stable"
            } else {
                &self.stores.default_channel
            };
            let channel = req.get("channel").and_then(|v| v.as_str()).unwrap_or(default_ch);
            let target_os = req
                .get("target_os")
                .and_then(|v| v.as_str())
                .unwrap_or(current_target_os());
            let target_arch = req
                .get("target_arch")
                .and_then(|v| v.as_str())
                .unwrap_or(current_target_arch());
            let Some(cache) = self.stores.release_cache.as_ref() else {
                return (
                    json!({"ok": true, "has_release": false, "manifest": null}),
                    keep_alive,
                );
            };
            let Some(latest) =
                cache.latest_for(channel, target_os, target_arch, self.stores.release_trust.as_deref())
            else {
                return (
                    json!({"ok": true, "has_release": false, "manifest": null}),
                    keep_alive,
                );
            };
            let canon = canonical_signed_manifest_json(&latest.manifest);
            let mjson: Value = serde_json::from_str(&canon).unwrap_or(Value::Null);
            return (
                json!({
                    "ok": true,
                    "has_release": true,
                    "manifest": mjson,
                    "manifest_json": canon,
                }),
                keep_alive,
            );
        }

        if req_type == "release.chunk" {
            let Some(cache) = self.stores.release_cache.as_ref() else {
                return (
                    json!({"ok": false, "error": "release cache unavailable"}),
                    keep_alive,
                );
            };
            let sha = req.get("sha256").and_then(|v| v.as_str()).unwrap_or("");
            let offset = req.get("offset").and_then(|v| v.as_u64()).unwrap_or(0);
            let max_req = req
                .get("max_bytes")
                .and_then(|v| v.as_u64())
                .unwrap_or(MAX_MESH_CHUNK_RAW_BYTES as u64);
            let clamped = max_req.clamp(1, MAX_MESH_CHUNK_RAW_BYTES as u64) as usize;
            if self
                .stores
                .release_trust
                .as_ref()
                .map(|ts| ts.is_quarantined(sha))
                .unwrap_or(false)
            {
                return (json!({"ok": false, "error": "release quarantined"}), keep_alive);
            }
            return match cache.read_chunk(sha, offset, clamped) {
                Ok(chunk) => {
                    let b64 = base64::engine::general_purpose::STANDARD.encode(&chunk.data);
                    (
                        json!({
                            "ok": true,
                            "sha256": sha,
                            "offset": chunk.offset,
                            "size": chunk.data.len(),
                            "total_size": chunk.total_size,
                            "eof": chunk.eof,
                            "data_b64": b64,
                        }),
                        keep_alive,
                    )
                }
                Err(e) => (json!({"ok": false, "error": e.message}), keep_alive),
            };
        }

        if req_type == "config.latest" {
            let Some(cfg) = self.stores.mesh_config.as_ref() else {
                return (
                    json!({"ok": true, "has_bundle": false, "bundle": null}),
                    keep_alive,
                );
            };
            let ns = req.get("namespace").and_then(|v| v.as_str()).unwrap_or("");
            if !is_allowed_config_namespace(ns) {
                return (
                    json!({"ok": false, "error": format!("unknown config namespace: {ns}")}),
                    keep_alive,
                );
            }
            let Some(active_b) = cfg.active_bundle(ns) else {
                return (
                    json!({"ok": true, "namespace": ns, "has_bundle": false, "bundle": null}),
                    keep_alive,
                );
            };
            return (
                json!({
                    "ok": true,
                    "namespace": ns,
                    "has_bundle": true,
                    "bundle": bundle_to_json(&active_b),
                    "bundle_json": bundle_to_json_string(&active_b),
                }),
                keep_alive,
            );
        }

        if req_type == "config.sync" {
            let Some(cfg) = self.stores.mesh_config.as_ref() else {
                return (
                    json!({"ok": false, "error": "mesh config unavailable"}),
                    keep_alive,
                );
            };
            let bundle_str = if let Some(s) = req.get("bundle_json").and_then(|v| v.as_str()) {
                s.to_string()
            } else if let Some(b) = req.get("bundle").filter(|v| v.is_object()) {
                b.to_string()
            } else {
                self.record_audit(
                    audit_log,
                    peer_fp,
                    "config.sync",
                    &format!("peer:{}", active.peer_id),
                    "deny",
                    "missing_bundle",
                );
                return (json!({"ok": false, "error": "missing config bundle"}), keep_alive);
            };
            let res = cfg.verify_and_apply(&bundle_str, wall_now_ms(), false);
            let st_name = config_apply_status_name(res.status);
            self.record_audit(
                audit_log,
                peer_fp,
                "config.sync",
                &format!("peer:{}", active.peer_id),
                if res.ok() { "allow" } else { "deny" },
                st_name,
            );
            let mut rep = json!({
                "ok": res.ok(),
                "status": st_name,
                "message": res.message,
            });
            if let Some(app) = res.applied {
                rep["namespace"] = json!(app.ns);
                rep["revision"] = json!(app.revision);
                rep["sha256"] = json!(app.sha256);
            }
            if let Some(c) = res.conflict {
                rep["conflict"] = json!({
                    "ns": c.ns,
                    "current_revision": c.current_revision,
                    "current_sha256": c.current_sha256,
                    "incoming_revision": c.incoming_revision,
                    "incoming_sha256": c.incoming_sha256,
                    "incoming_parent_sha256": c.incoming_parent_sha256,
                    "diff_keys": c.diff_keys,
                });
            }
            return (rep, keep_alive);
        }

        keep_alive = false;
        self.record_audit(
            audit_log,
            peer_fp,
            &format!("mesh.{req_type}"),
            &format!("peer:{}", short_fingerprint(peer_fp)),
            "deny",
            "unsupported",
        );
        (json!({"ok": false, "error": "unsupported mesh request"}), keep_alive)
    }
}

#[allow(dead_code)]
fn _keep_error_code(_: ErrorCode) {}
