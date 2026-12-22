//! Ed25519 host identity, domain-separated signatures, SPKI fingerprints,
//! and strict TLS 1.3 mutual-auth (`rustls` + `ring`) compatible with C++ `daemon/crypto.cpp`.

use std::fmt;
use std::fs::{self, OpenOptions};
use std::io::{self, BufRead, BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::os::unix::fs::{OpenOptionsExt, PermissionsExt};
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use ed25519_dalek::{Signature, Signer, SigningKey, Verifier, VerifyingKey};
use pkcs8::{DecodePrivateKey, DecodePublicKey, EncodePrivateKey, EncodePublicKey, LineEnding};
use rand::RngCore;
use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::crypto::CryptoProvider;
use rustls::pki_types::{CertificateDer, PrivateKeyDer, ServerName, UnixTime};
use rustls::server::danger::{ClientCertVerified, ClientCertVerifier};
use rustls::{ClientConfig, ClientConnection, DigitallySignedStruct, ServerConfig, ServerConnection, SignatureScheme};
use sha2::{Digest, Sha256};
use side2_proto::{ErrorCode, Problem};
use x509_parser::prelude::FromDer;

pub mod known_peers;
pub use known_peers::*;

const ED25519_OID: &str = "1.3.101.112";

pub fn hex_encode(data: &[u8]) -> String {
    hex::encode(data)
}

pub fn hex_decode(s: &str) -> Option<Vec<u8>> {
    hex::decode(s).ok()
}

pub fn sha256_bytes(data: &[u8]) -> [u8; 32] {
    let mut h = Sha256::new();
    h.update(data);
    h.finalize().into()
}

pub fn sha256_hex(data: &[u8]) -> String {
    hex::encode(sha256_bytes(data))
}

pub fn random_bytes(count: usize) -> Vec<u8> {
    let mut buf = vec![0u8; count];
    rand::rngs::OsRng.fill_bytes(&mut buf);
    buf
}

pub fn random_hex(num_bytes: usize) -> String {
    hex::encode(random_bytes(num_bytes))
}

pub fn constant_time_equal(a: &[u8], b: &[u8]) -> bool {
    use subtle::ConstantTimeEq;
    a.len() == b.len() && bool::from(a.ct_eq(b))
}

pub fn short_fingerprint(fp: &str) -> &str {
    let end = fp.len().min(16);
    &fp[..end]
}

pub fn spki_fingerprint_from_der(spki_der: &[u8]) -> String {
    sha256_hex(spki_der)
}

pub fn spki_fingerprint_from_pubkey_pem(pubkey_pem: &str) -> Result<String, Problem> {
    let vk = VerifyingKey::from_public_key_pem(pubkey_pem)
        .map_err(|e| Problem::invalid(format!("invalid Ed25519 public key PEM: {e}")))?;
    let der = vk
        .to_public_key_der()
        .map_err(|e| Problem::invalid(format!("SPKI DER encode failed: {e}")))?;
    Ok(spki_fingerprint_from_der(der.as_bytes()))
}

pub fn derive_short_code(inviter_fp: &str, invite_id: &str, secret_sha256: &str) -> String {
    let input = format!("side2:mesh-short-code:{inviter_fp}:{invite_id}:{secret_sha256}");
    let digest = sha256_bytes(input.as_bytes());
    const ALPHA: &[u8] = b"23456789ABCDEFGHJKMNPQRSTUVWXYZ";
    let mut code = String::with_capacity(9);
    for (i, &b) in digest.iter().take(8).enumerate() {
        if i == 4 {
            code.push('-');
        }
        code.push(ALPHA[(b as usize) % ALPHA.len()] as char);
    }
    code
}

pub fn generate_ed25519_keypair_pem() -> Result<(String, String, String), Problem> {
    let sk = SigningKey::generate(&mut rand::rngs::OsRng);
    let vk = sk.verifying_key();
    let priv_pem = sk
        .to_pkcs8_pem(LineEnding::LF)
        .map_err(|e| Problem::io(format!("encode Ed25519 private key: {e}")))?
        .to_string();
    let pub_pem = vk
        .to_public_key_pem(LineEnding::LF)
        .map_err(|e| Problem::io(format!("encode Ed25519 public key: {e}")))?;
    let fp = spki_fingerprint_from_pubkey_pem(&pub_pem)?;
    Ok((priv_pem, pub_pem, fp))
}

fn build_domain_message(domain: &str, payload: &[u8]) -> Result<Vec<u8>, Problem> {
    if domain.is_empty() || domain.as_bytes().contains(&0) {
        return Err(Problem::invalid(
            "signature domain must be non-empty without NUL bytes",
        ));
    }
    let mut msg = Vec::with_capacity(6 + domain.len() + 1 + payload.len());
    msg.extend_from_slice(b"side2:");
    msg.extend_from_slice(domain.as_bytes());
    msg.push(0);
    msg.extend_from_slice(payload);
    Ok(msg)
}

pub(crate) fn write_file_atomic_pub(path: &Path, content: &[u8], mode: u32) -> Result<(), Problem> {
    write_file_atomic(path, content, mode)
}

fn write_file_atomic(path: &Path, content: &[u8], mode: u32) -> Result<(), Problem> {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent)
            .map_err(|e| Problem::io(format!("create_dir_all {}: {e}", parent.display())))?;
    }
    let tmp = PathBuf::from(format!(
        "{}.tmp.{}.{}",
        path.display(),
        std::process::id(),
        random_hex(6)
    ));
    let mut file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(mode)
        .open(&tmp)
        .map_err(|e| Problem::io(format!("open temp {}: {e}", tmp.display())))?;
    if let Err(e) = file.write_all(content).and_then(|_| file.sync_all()) {
        let _ = fs::remove_file(&tmp);
        return Err(Problem::io(format!("write {}: {e}", tmp.display())));
    }
    drop(file);
    if let Err(e) = fs::rename(&tmp, path) {
        let _ = fs::remove_file(&tmp);
        return Err(Problem::io(format!("rename {}: {e}", path.display())));
    }
    Ok(())
}

fn read_regular_file(path: &Path, require_private: bool) -> Result<Option<String>, Problem> {
    let meta = match fs::symlink_metadata(path) {
        Ok(m) => m,
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(e) => return Err(Problem::io(format!("stat {}: {e}", path.display()))),
    };
    if !meta.file_type().is_file() {
        return Err(Problem::invalid(format!("{} is not a regular file", path.display())));
    }
    if require_private && (meta.permissions().mode() & 0o077) != 0 {
        return Err(Problem::invalid(format!(
            "{} must have mode 0600 (no group/other permissions)",
            path.display()
        )));
    }
    let s = fs::read_to_string(path)
        .map_err(|e| Problem::io(format!("read {}: {e}", path.display())))?;
    Ok(Some(s))
}

pub fn extract_ed25519_spki_from_cert_der(cert_der: &[u8]) -> Result<(String, String), Problem> {
    let (_, cert) = x509_parser::certificate::X509Certificate::from_der(cert_der)
        .map_err(|e| Problem::invalid(format!("invalid X.509 DER: {e}")))?;
    let spki = cert.public_key();
    if spki.algorithm.algorithm.to_id_string() != ED25519_OID {
        return Err(Problem::invalid("certificate public key is not Ed25519"));
    }
    let fp = spki_fingerprint_from_der(spki.raw);
    let pub_pem = pem::encode_config(
        &pem::Pem::new("PUBLIC KEY", spki.raw.to_vec()),
        pem::EncodeConfig::new().set_line_ending(pem::LineEnding::LF),
    );
    Ok((fp, pub_pem))
}

fn generate_self_signed_cert_pem(private_key_pem: &str, fp: &str) -> Result<String, Problem> {
    let key_pair = rcgen::KeyPair::from_pem(private_key_pem)
        .map_err(|e| Problem::io(format!("rcgen KeyPair::from_pem: {e}")))?;
    let mut params = rcgen::CertificateParams::new(Vec::<String>::new())
        .map_err(|e| Problem::io(format!("rcgen params: {e}")))?;
    let mut serial_bytes = [0u8; 8];
    rand::rngs::OsRng.fill_bytes(&mut serial_bytes);
    let mut serial = u64::from_be_bytes(serial_bytes) & 0x7FFF_FFFF_FFFF_FFFF;
    if serial == 0 {
        serial = 1;
    }
    params.serial_number = Some(rcgen::SerialNumber::from(serial));
    let now = time::OffsetDateTime::now_utc();
    params.not_before = now - time::Duration::seconds(300);
    params.not_after = now + time::Duration::days(10 * 365);
    params.distinguished_name = rcgen::DistinguishedName::new();
    params.distinguished_name.push(
        rcgen::DnType::CommonName,
        format!("side2-host-{}", short_fingerprint(fp)),
    );
    let cert = params
        .self_signed(&key_pair)
        .map_err(|e| Problem::io(format!("rcgen self_signed: {e}")))?;
    Ok(cert.pem())
}

#[derive(Debug, Clone)]
pub struct HostIdentity {
    pub state_dir: PathBuf,
    pub host_label: String,
    pub private_key_pem: String,
    pub public_key_pem: String,
    pub cert_pem: String,
    pub fingerprint_hex: String,
}

impl HostIdentity {
    pub fn short_id(&self) -> &str {
        short_fingerprint(&self.fingerprint_hex)
    }

    pub fn load_or_create(
        state_dir: impl AsRef<Path>,
        host_label: impl Into<String>,
    ) -> Result<Self, Problem> {
        let state_dir = state_dir.as_ref().to_path_buf();
        let host_label = host_label.into();
        let key_path = state_dir.join("host.key");
        let pub_path = state_dir.join("host.pub");
        let crt_path = state_dir.join("host.crt");

        if let Some(key_pem) = read_regular_file(&key_path, true)? {
            let sk = SigningKey::from_pkcs8_pem(&key_pem)
                .map_err(|e| Problem::invalid(format!("invalid host.key Ed25519 PEM: {e}")))?;
            let vk = sk.verifying_key();
            let computed_pub_pem = vk
                .to_public_key_pem(LineEnding::LF)
                .map_err(|e| Problem::io(format!("encode host.pub: {e}")))?;
            let fp = spki_fingerprint_from_pubkey_pem(&computed_pub_pem)?;

            let public_key_pem = match read_regular_file(&pub_path, false)? {
                Some(existing) => {
                    if spki_fingerprint_from_pubkey_pem(&existing)? != fp {
                        return Err(Problem::invalid(
                            "host.pub fingerprint does not match host.key",
                        ));
                    }
                    existing
                }
                None => {
                    write_file_atomic(&pub_path, computed_pub_pem.as_bytes(), 0o644)?;
                    computed_pub_pem
                }
            };

            let cert_pem = match read_regular_file(&crt_path, false)? {
                Some(existing) => {
                    let p = pem::parse(&existing)
                        .map_err(|e| Problem::invalid(format!("invalid host.crt PEM: {e}")))?;
                    let (cert_fp, _) = extract_ed25519_spki_from_cert_der(p.contents())?;
                    if cert_fp != fp {
                        return Err(Problem::invalid(
                            "host.crt public key does not match host.key",
                        ));
                    }
                    existing
                }
                None => {
                    let generated = generate_self_signed_cert_pem(&key_pem, &fp)?;
                    write_file_atomic(&crt_path, generated.as_bytes(), 0o644)?;
                    generated
                }
            };

            return Ok(Self {
                state_dir,
                host_label,
                private_key_pem: key_pem,
                public_key_pem,
                cert_pem,
                fingerprint_hex: fp,
            });
        }

        let sk = SigningKey::generate(&mut rand::rngs::OsRng);
        let vk = sk.verifying_key();
        let private_key_pem = sk
            .to_pkcs8_pem(LineEnding::LF)
            .map_err(|e| Problem::io(format!("encode host.key: {e}")))?
            .to_string();
        let public_key_pem = vk
            .to_public_key_pem(LineEnding::LF)
            .map_err(|e| Problem::io(format!("encode host.pub: {e}")))?;
        let fingerprint_hex = spki_fingerprint_from_pubkey_pem(&public_key_pem)?;
        let cert_pem = generate_self_signed_cert_pem(&private_key_pem, &fingerprint_hex)?;

        write_file_atomic(&key_path, private_key_pem.as_bytes(), 0o600)?;
        write_file_atomic(&pub_path, public_key_pem.as_bytes(), 0o644)?;
        write_file_atomic(&crt_path, cert_pem.as_bytes(), 0o644)?;

        Ok(Self {
            state_dir,
            host_label,
            private_key_pem,
            public_key_pem,
            cert_pem,
            fingerprint_hex,
        })
    }

    pub fn ed25519_sign(&self, domain: &str, payload: &[u8]) -> Result<[u8; 64], Problem> {
        let msg = build_domain_message(domain, payload)?;
        let sk = SigningKey::from_pkcs8_pem(&self.private_key_pem)
            .map_err(|e| Problem::invalid(format!("invalid private key: {e}")))?;
        Ok(sk.sign(&msg).to_bytes())
    }

    pub fn ed25519_verify(pubkey_pem: &str, domain: &str, payload: &[u8], sig: &[u8]) -> bool {
        if sig.len() != 64 {
            return false;
        }
        let Ok(msg) = build_domain_message(domain, payload) else {
            return false;
        };
        let Ok(vk) = VerifyingKey::from_public_key_pem(pubkey_pem) else {
            return false;
        };
        let Ok(sig_arr): Result<[u8; 64], _> = sig.try_into() else {
            return false;
        };
        vk.verify(&msg, &Signature::from_bytes(&sig_arr)).is_ok()
    }

    fn tls_cert_and_key(&self) -> Result<(Vec<CertificateDer<'static>>, PrivateKeyDer<'static>), Problem> {
        let cert_pem = pem::parse(&self.cert_pem)
            .map_err(|e| Problem::invalid(format!("invalid cert PEM: {e}")))?;
        let key_pem = pem::parse(&self.private_key_pem)
            .map_err(|e| Problem::invalid(format!("invalid key PEM: {e}")))?;
        Ok((
            vec![CertificateDer::from(cert_pem.into_contents())],
            PrivateKeyDer::try_from(key_pem.into_contents())
                .map_err(|e| Problem::invalid(format!("invalid PKCS#8 key DER: {e}")))?,
        ))
    }
}

pub type PeerVerifierFn = Arc<dyn Fn(&str, &str) -> bool + Send + Sync>;

struct Ed25519PinVerifier {
    provider: Arc<CryptoProvider>,
    verifier: PeerVerifierFn,
    last_peer: Mutex<Option<(String, String)>>,
}

impl fmt::Debug for Ed25519PinVerifier {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Ed25519PinVerifier").finish()
    }
}

impl Ed25519PinVerifier {
    fn new(provider: Arc<CryptoProvider>, verifier: PeerVerifierFn) -> Self {
        Self {
            provider,
            verifier,
            last_peer: Mutex::new(None),
        }
    }

    fn check_cert(&self, end_entity: &CertificateDer<'_>) -> Result<(), rustls::Error> {
        let (fp, pub_pem) = extract_ed25519_spki_from_cert_der(end_entity.as_ref())
            .map_err(|e| rustls::Error::General(e.message))?;
        if !(self.verifier)(&fp, &pub_pem) {
            return Err(rustls::Error::General("peer Ed25519 fingerprint rejected".into()));
        }
        *self.last_peer.lock().unwrap() = Some((fp, pub_pem));
        Ok(())
    }

    fn take_last_peer(&self) -> Option<(String, String)> {
        self.last_peer.lock().unwrap().clone()
    }
}

impl ServerCertVerifier for Ed25519PinVerifier {
    fn verify_server_cert(
        &self,
        end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp_response: &[u8],
        _now: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        self.check_cert(end_entity)?;
        Ok(ServerCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Err(rustls::Error::PeerIncompatible(
            rustls::PeerIncompatible::Tls12NotOffered,
        ))
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls13_signature(
            message,
            cert,
            dss,
            &self.provider.signature_verification_algorithms,
        )
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        vec![SignatureScheme::ED25519]
    }
}

impl ClientCertVerifier for Ed25519PinVerifier {
    fn root_hint_subjects(&self) -> &[rustls::DistinguishedName] {
        &[]
    }

    fn verify_client_cert(
        &self,
        end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _now: UnixTime,
    ) -> Result<ClientCertVerified, rustls::Error> {
        self.check_cert(end_entity)?;
        Ok(ClientCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Err(rustls::Error::PeerIncompatible(
            rustls::PeerIncompatible::Tls12NotOffered,
        ))
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls13_signature(
            message,
            cert,
            dss,
            &self.provider.signature_verification_algorithms,
        )
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        vec![SignatureScheme::ED25519]
    }

    fn client_auth_mandatory(&self) -> bool {
        true
    }
}

/// Strict TLS 1.3 mutual-auth client & server configs matching C++ `MeshTlsContext`.
pub struct MeshTlsServerConfig {
    pub config: Arc<ServerConfig>,
    verifier: Arc<Ed25519PinVerifier>,
}

#[allow(deprecated)]
fn tls_crypto_provider() -> Arc<CryptoProvider> {
    Arc::new(rustls::crypto::ring::default_provider())
}

impl MeshTlsServerConfig {
    pub fn new(identity: &HostIdentity, verifier: PeerVerifierFn) -> Result<Self, Problem> {
        let provider = tls_crypto_provider();
        let pin_verifier = Arc::new(Ed25519PinVerifier::new(provider.clone(), verifier));
        let (certs, key) = identity.tls_cert_and_key()?;
        let mut config = ServerConfig::builder_with_provider(provider)
            .with_protocol_versions(&[&rustls::version::TLS13])
            .map_err(|e| Problem::io(format!("TLS 1.3 server builder: {e}")))?
            .with_client_cert_verifier(pin_verifier.clone())
            .with_single_cert(certs, key)
            .map_err(|e| Problem::invalid(format!("TLS server cert/key: {e}")))?;
        config.max_early_data_size = 0;
        config.send_tls13_tickets = 0;
        config.session_storage = Arc::new(rustls::server::NoServerSessionStorage {});
        Ok(Self {
            config: Arc::new(config),
            verifier: pin_verifier,
        })
    }

    pub fn new_connection(&self) -> Result<ServerConnection, Problem> {
        ServerConnection::new(self.config.clone())
            .map_err(|e| Problem::io(format!("ServerConnection::new: {e}")))
    }

    pub fn last_verified_peer(&self) -> Option<(String, String)> {
        self.verifier.take_last_peer()
    }
}

pub struct MeshTlsClientConfig {
    pub config: Arc<ClientConfig>,
    verifier: Arc<Ed25519PinVerifier>,
}

impl MeshTlsClientConfig {
    pub fn new(identity: &HostIdentity, verifier: PeerVerifierFn) -> Result<Self, Problem> {
        let provider = tls_crypto_provider();
        let pin_verifier = Arc::new(Ed25519PinVerifier::new(provider.clone(), verifier));
        let (certs, key) = identity.tls_cert_and_key()?;
        let mut config = ClientConfig::builder_with_provider(provider)
            .with_protocol_versions(&[&rustls::version::TLS13])
            .map_err(|e| Problem::io(format!("TLS 1.3 client builder: {e}")))?
            .dangerous()
            .with_custom_certificate_verifier(pin_verifier.clone())
            .with_client_auth_cert(certs, key)
            .map_err(|e| Problem::invalid(format!("TLS client cert/key: {e}")))?;
        config.resumption = rustls::client::Resumption::disabled();
        config.enable_early_data = false;
        Ok(Self {
            config: Arc::new(config),
            verifier: pin_verifier,
        })
    }

    pub fn new_connection(&self) -> Result<ClientConnection, Problem> {
        let sni = ServerName::try_from("side2-mesh")
            .map_err(|e| Problem::invalid(format!("invalid SNI: {e}")))?;
        ClientConnection::new(self.config.clone(), sni)
            .map_err(|e| Problem::io(format!("ClientConnection::new: {e}")))
    }

    pub fn last_verified_peer(&self) -> Option<(String, String)> {
        self.verifier.take_last_peer()
    }
}

/// Phase 0 blocking mTLS 1.3 `mesh.ping` client compatible with C++ `daemon/mesh_server.cpp`.
pub fn mesh_ping_client(
    identity: &HostIdentity,
    addr: &str,
    expected_fp: &str,
    timeout: Duration,
) -> Result<serde_json::Value, Problem> {
    let expected = expected_fp.to_string();
    let tls_cfg = MeshTlsClientConfig::new(
        identity,
        Arc::new(move |fp, _| constant_time_equal(fp.as_bytes(), expected.as_bytes())),
    )?;
    let mut tcp = TcpStream::connect(addr)
        .map_err(|e| Problem::io(format!("connect {addr}: {e}")))?;
    tcp.set_read_timeout(Some(timeout))
        .map_err(|e| Problem::io(format!("set_read_timeout: {e}")))?;
    tcp.set_write_timeout(Some(timeout))
        .map_err(|e| Problem::io(format!("set_write_timeout: {e}")))?;

    let mut conn = tls_cfg.new_connection()?;
    let mut stream = rustls::Stream::new(&mut conn, &mut tcp);
    stream
        .write_all(b"{\"type\":\"mesh.ping\"}\n")
        .map_err(|e| Problem::io(format!("mTLS write failed: {e}")))?;
    stream
        .flush()
        .map_err(|e| Problem::io(format!("mTLS flush failed: {e}")))?;

    let mut line = String::new();
    let mut reader = BufReader::new(stream);
    reader
        .read_line(&mut line)
        .map_err(|e| Problem::io(format!("mTLS read failed: {e}")))?;
    serde_json::from_str(line.trim())
        .map_err(|e| Problem::new(ErrorCode::Invalid, format!("invalid mesh.ping JSON: {e}")))
}

/// Phase 0 blocking mTLS 1.3 `mesh.ping` single-shot server for verifying C++ `side2ctl mesh ping`.
pub fn serve_one_mesh_ping(
    identity: &HostIdentity,
    listen_addr: &str,
    expected_fp: &str,
    on_bound: impl FnOnce(String),
) -> Result<serde_json::Value, Problem> {
    let listener = TcpListener::bind(listen_addr)
        .map_err(|e| Problem::io(format!("bind {listen_addr}: {e}")))?;
    let bound = listener
        .local_addr()
        .map_err(|e| Problem::io(format!("local_addr: {e}")))?
        .to_string();
    on_bound(bound);

    let expected = expected_fp.to_string();
    let tls_cfg = MeshTlsServerConfig::new(
        identity,
        Arc::new(move |fp, _| constant_time_equal(fp.as_bytes(), expected.as_bytes())),
    )?;

    let (mut tcp, _) = listener
        .accept()
        .map_err(|e| Problem::io(format!("accept: {e}")))?;
    tcp.set_read_timeout(Some(Duration::from_secs(15)))
        .map_err(|e| Problem::io(format!("set_read_timeout: {e}")))?;
    tcp.set_write_timeout(Some(Duration::from_secs(15)))
        .map_err(|e| Problem::io(format!("set_write_timeout: {e}")))?;

    let mut conn = tls_cfg.new_connection()?;
    while conn.is_handshaking() {
        conn.complete_io(&mut tcp)
            .map_err(|e| Problem::io(format!("mTLS server handshake failed: {e}")))?;
    }

    let mut req_buf = Vec::new();
    let mut byte = [0u8; 1];
    loop {
        let mut stream = rustls::Stream::new(&mut conn, &mut tcp);
        match stream.read(&mut byte) {
            Ok(0) => break,
            Ok(_) => {
                if byte[0] == b'\n' {
                    break;
                }
                req_buf.push(byte[0]);
                if req_buf.len() > 65536 {
                    return Err(Problem::limit("mesh request too large"));
                }
            }
            Err(e) => return Err(Problem::io(format!("mTLS server read: {e}"))),
        }
    }

    let req: serde_json::Value = serde_json::from_slice(&req_buf)
        .map_err(|e| Problem::invalid(format!("invalid mesh request JSON: {e}")))?;
    let reply = serde_json::json!({
        "ok": true,
        "peer_id": format!("peer-{}", identity.short_id()),
        "label": identity.host_label,
        "fingerprint": identity.fingerprint_hex,
    });
    let mut reply_line = reply.to_string();
    reply_line.push('\n');
    let mut stream = rustls::Stream::new(&mut conn, &mut tcp);
    stream
        .write_all(reply_line.as_bytes())
        .map_err(|e| Problem::io(format!("mTLS server write: {e}")))?;
    stream
        .flush()
        .map_err(|e| Problem::io(format!("mTLS server flush: {e}")))?;
    Ok(req)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn identity_sign_verify_and_loopback_mtls13() {
        let base = std::env::temp_dir().join(format!("side2-crypto-test-{}", random_hex(6)));
        let dir_a = base.join("a");
        let dir_b = base.join("b");
        let id_a = HostIdentity::load_or_create(&dir_a, "node-a").unwrap();
        let id_b = HostIdentity::load_or_create(&dir_b, "node-b").unwrap();

        // Reload matches identically.
        let id_a2 = HostIdentity::load_or_create(&dir_a, "node-a").unwrap();
        assert_eq!(id_a.fingerprint_hex, id_a2.fingerprint_hex);
        assert_eq!(id_a.fingerprint_hex.len(), 64);

        // Domain-separated Ed25519 sign/verify.
        let sig = id_a.ed25519_sign("mesh-test", b"hello-world").unwrap();
        assert!(HostIdentity::ed25519_verify(
            &id_a.public_key_pem,
            "mesh-test",
            b"hello-world",
            &sig
        ));
        assert!(!HostIdentity::ed25519_verify(
            &id_a.public_key_pem,
            "other-domain",
            b"hello-world",
            &sig
        ));

        // Live mTLS 1.3 loopback handshake & mesh.ping.
        let (tx, rx) = std::sync::mpsc::channel();
        let id_b_srv = id_b.clone();
        let fp_a = id_a.fingerprint_hex.clone();
        let srv = std::thread::spawn(move || {
            serve_one_mesh_ping(&id_b_srv, "127.0.0.1:0", &fp_a, move |addr| {
                let _ = tx.send(addr);
            })
            .unwrap()
        });

        let addr = rx.recv().unwrap();
        let reply = mesh_ping_client(&id_a, &addr, &id_b.fingerprint_hex, Duration::from_secs(5))
            .unwrap();
        assert_eq!(reply["ok"], serde_json::Value::Bool(true));
        assert_eq!(reply["fingerprint"], serde_json::Value::String(id_b.fingerprint_hex.clone()));
        let req = srv.join().unwrap();
        assert_eq!(req["type"], "mesh.ping");

        let _ = fs::remove_dir_all(&base);
    }
}
