//! Signed release manifests, trusted release keys, persistent trust/quarantine
//! store (`update_trust.json`), and bounded disk-capped chunked release cache
//! (`daemon/release.{hpp,cpp}`).

use std::collections::BTreeMap;
use std::fs::{self, OpenOptions};
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::os::fd::AsRawFd;
use std::os::unix::fs::{FileExt, MetadataExt, OpenOptionsExt, PermissionsExt};
use std::path::{Path, PathBuf};
use std::sync::Mutex;

use serde_json::{json, Map, Value};
use sha2::{Digest, Sha256};
use side2_crypto::{
    generate_ed25519_keypair_pem, hex_decode, hex_encode, random_hex,
    spki_fingerprint_from_pubkey_pem, HostIdentity,
};
use side2_proto::{valid_utf8, ErrorCode, Problem, PROTOCOL_VERSION};

use crate::fs_util::{private_directory, write_file_atomic_mode};
use crate::strict_json::{canonical_json_string, parse_json_strict};

pub const RELEASE_MANIFEST_SCHEMA_VERSION: u32 = 1;
pub const RELEASE_TRUST_SCHEMA_VERSION: u32 = 1;
pub const RELEASE_MANIFEST_DOMAIN: &str = "release-manifest-v1";
pub const RELEASE_PRODUCT: &str = "side2d";
pub const MAX_RELEASE_BINARY_BYTES: u64 = 128 * 1024 * 1024;
pub const MAX_RELEASE_CHUNK_BYTES: usize = 256 * 1024;
pub const DEFAULT_RELEASE_CACHE_MAX_BYTES: u64 = 256 * 1024 * 1024;
pub const RELEASE_MAX_CLOCK_SKEW_MS: u64 = 300_000;
pub const RELEASE_TRUST_HISTORY_LIMIT: usize = 50;

const MAX_MANIFEST_BYTES: usize = 64 * 1024;
const MAX_TRUST_FILE_BYTES: usize = 2 * 1024 * 1024;
const MAX_KEYS_FILE_BYTES: usize = 512 * 1024;

pub fn current_release_version() -> &'static str {
    option_env!("SIDE2_BUILD_VERSION").unwrap_or("0.4.0-dev")
}

pub fn current_release_git_sha() -> &'static str {
    option_env!("SIDE2_GIT_SHA").unwrap_or("dev")
}

pub fn current_target_os() -> &'static str {
    if cfg!(target_os = "linux") {
        "linux"
    } else {
        "unknown"
    }
}

pub fn current_target_arch() -> &'static str {
    if cfg!(target_arch = "x86_64") {
        "x86_64"
    } else if cfg!(target_arch = "aarch64") {
        "aarch64"
    } else {
        "unknown"
    }
}

pub fn current_abi_floor() -> &'static str {
    option_env!("SIDE2_ABI_FLOOR").unwrap_or("glibc-2.38")
}

pub fn current_state_schema_version() -> u32 {
    1
}

pub fn current_holder_protocol_rev() -> u32 {
    PROTOCOL_VERSION as u32
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HostReleaseCaps {
    pub target_os: String,
    pub target_arch: String,
    pub state_schema: u32,
    pub oldest_holder_rev: u32,
    pub abi_floor: String,
}

impl HostReleaseCaps {
    pub fn local_default() -> Self {
        Self {
            target_os: current_target_os().to_string(),
            target_arch: current_target_arch().to_string(),
            state_schema: current_state_schema_version(),
            oldest_holder_rev: current_holder_protocol_rev(),
            abi_floor: current_abi_floor().to_string(),
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FileDigestInfo {
    pub size: u64,
    pub sha256_hex: String,
}

fn is_lower_hex(s: &str, expected: usize) -> bool {
    s.len() == expected && s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

fn is_valid_key_id(id: &str) -> bool {
    !id.is_empty()
        && id.len() <= 128
        && id.bytes().all(|b| {
            b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.' | b':')
        })
}

fn is_valid_channel(ch: &str) -> bool {
    matches!(ch, "stable" | "canary")
}

fn is_valid_arch(arch: &str) -> bool {
    matches!(arch, "x86_64" | "aarch64")
}

fn is_valid_ident(s: &str, max_len: usize) -> bool {
    !s.is_empty()
        && s.len() <= max_len
        && valid_utf8(s.as_bytes())
        && !s.bytes().any(|b| matches!(b, 0 | b'\r' | b'\n'))
}

fn hash_file_obj(file: &mut fs::File, label: &str, max_bytes: u64) -> Result<FileDigestInfo, Problem> {
    let meta = file
        .metadata()
        .map_err(|e| Problem::io(format!("fstat {label}: {e}")))?;
    if !meta.file_type().is_file() {
        return Err(Problem::invalid(format!("expected regular file: {label}")));
    }
    if meta.size() == 0 {
        return Err(Problem::invalid(format!("release binary is empty: {label}")));
    }
    if meta.size() > max_bytes {
        return Err(Problem::limit(format!(
            "release binary exceeds size limit: {label}"
        )));
    }
    file.seek(SeekFrom::Start(0))
        .map_err(|e| Problem::io(format!("lseek {label}: {e}")))?;

    let mut hasher = Sha256::new();
    let mut buf = [0u8; 65536];
    let mut total = 0u64;
    loop {
        let n = file
            .read(&mut buf)
            .map_err(|e| Problem::io(format!("read {label}: {e}")))?;
        if n == 0 {
            break;
        }
        total += n as u64;
        if total > max_bytes {
            return Err(Problem::limit(format!(
                "release binary grew past size limit: {label}"
            )));
        }
        hasher.update(&buf[..n]);
    }
    if total == 0 {
        return Err(Problem::invalid(format!("release binary is empty: {label}")));
    }
    Ok(FileDigestInfo {
        size: total,
        sha256_hex: hex_encode(&hasher.finalize()),
    })
}

pub fn hash_file_streaming(path: impl AsRef<Path>, max_bytes: u64) -> Result<FileDigestInfo, Problem> {
    let p = path.as_ref();
    let mut file = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC)
        .open(p)
        .map_err(|e| Problem::io(format!("open {}: {e}", p.display())))?;
    hash_file_obj(&mut file, &p.to_string_lossy(), max_bytes)
}

fn read_regular_bounded(path: &Path, max_bytes: usize) -> Result<Option<String>, Problem> {
    let mut file = match OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW | libc::O_NONBLOCK)
        .open(path)
    {
        Ok(f) => f,
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(e) => return Err(Problem::io(format!("open {}: {e}", path.display()))),
    };
    let meta = file
        .metadata()
        .map_err(|e| Problem::io(format!("fstat {}: {e}", path.display())))?;
    if !meta.file_type().is_file() {
        return Err(Problem::invalid(format!(
            "expected regular file at {}",
            path.display()
        )));
    }
    if meta.size() as usize > max_bytes {
        return Err(Problem::limit(format!(
            "file exceeds size limit: {}",
            path.display()
        )));
    }
    let mut buf = Vec::with_capacity(meta.size() as usize);
    file.read_to_end(&mut buf)
        .map_err(|e| Problem::io(format!("read {}: {e}", path.display())))?;
    if buf.len() > max_bytes {
        return Err(Problem::limit(format!(
            "file grew beyond size limit: {}",
            path.display()
        )));
    }
    String::from_utf8(buf)
        .map(Some)
        .map_err(|_| Problem::invalid(format!("invalid UTF-8 in {}", path.display())))
}

#[derive(Debug, Clone)]
pub struct GeneratedReleaseKeypair {
    pub key_id: String,
    pub private_key_pem: String,
    pub public_key_pem: String,
    pub fingerprint_hex: String,
    pub private_key_path: PathBuf,
    pub public_key_path: PathBuf,
}

pub fn generate_release_keypair(
    priv_key_path: impl AsRef<Path>,
    pub_key_path: impl AsRef<Path>,
    key_id: &str,
) -> Result<GeneratedReleaseKeypair, Problem> {
    if !is_valid_key_id(key_id) {
        return Err(Problem::invalid("invalid release key_id"));
    }
    let priv_p = priv_key_path.as_ref();
    let pub_p = pub_key_path.as_ref();
    if priv_p.as_os_str().is_empty() || pub_p.as_os_str().is_empty() {
        return Err(Problem::invalid("key paths must not be empty"));
    }
    if priv_p == pub_p {
        return Err(Problem::invalid("private and public key paths must differ"));
    }
    let (private_key_pem, public_key_pem, fingerprint_hex) = generate_ed25519_keypair_pem()?;
    write_file_atomic_mode(priv_p, private_key_pem.as_bytes(), 0o600)?;
    let pub_entry = TrustedReleaseKeys::format_public_key_entry(key_id, &public_key_pem)?;
    write_file_atomic_mode(pub_p, pub_entry.as_bytes(), 0o644)?;
    Ok(GeneratedReleaseKeypair {
        key_id: key_id.to_string(),
        private_key_pem,
        public_key_pem,
        fingerprint_hex,
        private_key_path: priv_p.to_path_buf(),
        public_key_path: pub_p.to_path_buf(),
    })
}

#[derive(Debug, Clone, Default)]
pub struct TrustedReleaseKeys {
    keys: BTreeMap<String, String>,
}

impl TrustedReleaseKeys {
    pub fn format_public_key_entry(key_id: &str, pubkey_pem: &str) -> Result<String, Problem> {
        if !is_valid_key_id(key_id) {
            return Err(Problem::invalid("invalid release key_id"));
        }
        let _ = spki_fingerprint_from_pubkey_pem(pubkey_pem)?;
        let mut out = format!("# key_id: {key_id}\n{pubkey_pem}");
        if !out.ends_with('\n') {
            out.push('\n');
        }
        Ok(out)
    }

    pub fn parse(text: &str) -> Result<Self, Problem> {
        let mut store = Self::default();
        let mut pending_key_id = String::new();
        let mut in_pem = false;
        let mut pem_buf = String::new();

        for raw_line in text.lines() {
            let line = raw_line.trim_end_matches('\r');
            let trimmed = line.trim();
            if in_pem {
                pem_buf.push_str(line);
                pem_buf.push('\n');
                if trimmed == "-----END PUBLIC KEY-----" {
                    if pending_key_id.is_empty() {
                        return Err(Problem::invalid(
                            "public key PEM missing preceding key_id header",
                        ));
                    }
                    if store.contains(&pending_key_id) {
                        return Err(Problem::invalid(format!(
                            "duplicate trusted release key_id: {pending_key_id}"
                        )));
                    }
                    let kid = std::mem::take(&mut pending_key_id);
                    store.add_key(kid, std::mem::take(&mut pem_buf))?;
                    in_pem = false;
                }
                continue;
            }
            if trimmed.is_empty() {
                continue;
            }
            let sv = trimmed
                .strip_prefix('#')
                .map(|s| s.trim_start_matches([' ', '\t']))
                .unwrap_or(trimmed);
            if let Some(rest) = sv.strip_prefix("key_id:").or_else(|| sv.strip_prefix("key_id=")) {
                let id = rest.trim();
                if !is_valid_key_id(id) {
                    return Err(Problem::invalid(format!(
                        "invalid key_id in trusted_release_keys.pub: {id}"
                    )));
                }
                pending_key_id = id.to_string();
                continue;
            }
            if trimmed.starts_with('#') {
                continue;
            }
            if trimmed == "-----BEGIN PUBLIC KEY-----" {
                if pending_key_id.is_empty() {
                    return Err(Problem::invalid(
                        "public key PEM missing preceding '# key_id: <id>'",
                    ));
                }
                in_pem = true;
                pem_buf = format!("{line}\n");
                continue;
            }
            return Err(Problem::invalid(format!(
                "unexpected line in trusted_release_keys.pub: {trimmed}"
            )));
        }
        if in_pem {
            return Err(Problem::invalid(
                "unterminated PUBLIC KEY PEM block in trusted keys",
            ));
        }
        if !pending_key_id.is_empty() {
            return Err(Problem::invalid(format!(
                "dangling key_id without PUBLIC KEY block: {pending_key_id}"
            )));
        }
        Ok(store)
    }

    pub fn load_file(path: impl AsRef<Path>) -> Result<Self, Problem> {
        let p = path.as_ref();
        let Some(raw) = read_regular_bounded(p, MAX_KEYS_FILE_BYTES)? else {
            return Err(Problem::missing(format!(
                "trusted release keys file not found: {}",
                p.display()
            )));
        };
        Self::parse(&raw)
    }

    pub fn add_key(&mut self, key_id: String, pubkey_pem: String) -> Result<(), Problem> {
        if !is_valid_key_id(&key_id) {
            return Err(Problem::invalid("invalid release key_id"));
        }
        let _ = spki_fingerprint_from_pubkey_pem(&pubkey_pem)?;
        self.keys.insert(key_id, pubkey_pem);
        Ok(())
    }

    pub fn remove_key(&mut self, key_id: &str) -> bool {
        self.keys.remove(key_id).is_some()
    }

    pub fn find_key(&self, key_id: &str) -> Option<&str> {
        self.keys.get(key_id).map(|s| s.as_str())
    }

    pub fn contains(&self, key_id: &str) -> bool {
        self.keys.contains_key(key_id)
    }

    pub fn is_empty(&self) -> bool {
        self.keys.is_empty()
    }

    pub fn len(&self) -> usize {
        self.keys.len()
    }

    pub fn keys(&self) -> &BTreeMap<String, String> {
        &self.keys
    }

    pub fn serialize(&self) -> Result<String, Problem> {
        let mut out = String::new();
        for (id, pem) in &self.keys {
            if !out.is_empty() {
                out.push('\n');
            }
            out.push_str(&Self::format_public_key_entry(id, pem)?);
        }
        Ok(out)
    }

    pub fn save_file(&self, path: impl AsRef<Path>) -> Result<(), Problem> {
        let s = self.serialize()?;
        write_file_atomic_mode(path.as_ref(), s.as_bytes(), 0o644)
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ReleaseManifest {
    pub schema_version: u32,
    pub product: String,
    pub channel: String,
    pub release_seq: u64,
    pub version: String,
    pub git_sha: String,
    pub target_os: String,
    pub target_arch: String,
    pub abi_floor: String,
    pub size: u64,
    pub sha256: String,
    pub min_state_schema: u32,
    pub max_state_schema: u32,
    pub min_holder_rev: u32,
    pub issued_at_ms: u64,
    pub expires_at_ms: u64,
    pub key_id: String,
    pub ed25519_sig: String,
}

#[derive(Debug, Clone)]
pub struct ReleaseSignParams {
    pub channel: String,
    pub release_seq: u64,
    pub version: String,
    pub git_sha: String,
    pub target_os: String,
    pub target_arch: String,
    pub abi_floor: String,
    pub min_state_schema: u32,
    pub max_state_schema: u32,
    pub min_holder_rev: u32,
    pub issued_at_ms: u64,
    pub expires_at_ms: u64,
}

impl Default for ReleaseSignParams {
    fn default() -> Self {
        Self {
            channel: "stable".to_string(),
            release_seq: 0,
            version: String::new(),
            git_sha: String::new(),
            target_os: "linux".to_string(),
            target_arch: String::new(),
            abi_floor: "glibc-2.38".to_string(),
            min_state_schema: 1,
            max_state_schema: 1,
            min_holder_rev: 1,
            issued_at_ms: 0,
            expires_at_ms: 0,
        }
    }
}

#[derive(Debug, Clone)]
pub struct SignedRelease {
    pub manifest: ReleaseManifest,
    pub canonical_json: String,
}

fn manifest_unsigned_value(m: &ReleaseManifest) -> Value {
    json!({
        "abi_floor": m.abi_floor,
        "channel": m.channel,
        "expires_at_ms": m.expires_at_ms,
        "git_sha": m.git_sha,
        "issued_at_ms": m.issued_at_ms,
        "key_id": m.key_id,
        "max_state_schema": m.max_state_schema,
        "min_holder_rev": m.min_holder_rev,
        "min_state_schema": m.min_state_schema,
        "product": m.product,
        "release_seq": m.release_seq,
        "schema_version": m.schema_version,
        "sha256": m.sha256,
        "size": m.size,
        "target_arch": m.target_arch,
        "target_os": m.target_os,
        "version": m.version,
    })
}

pub fn canonical_unsigned_manifest_json(m: &ReleaseManifest) -> String {
    canonical_json_string(&manifest_unsigned_value(m))
}

pub fn canonical_signed_manifest_json(m: &ReleaseManifest) -> String {
    let mut v = manifest_unsigned_value(m);
    if let Some(obj) = v.as_object_mut() {
        obj.insert("ed25519_sig".into(), Value::String(m.ed25519_sig.clone()));
    }
    canonical_json_string(&v)
}

fn validate_manifest_fields(m: &ReleaseManifest, require_sig: bool) -> Result<(), String> {
    if m.schema_version != RELEASE_MANIFEST_SCHEMA_VERSION {
        return Err("unsupported manifest schema_version".into());
    }
    if m.product != RELEASE_PRODUCT {
        return Err("manifest product must be 'side2d'".into());
    }
    if !is_valid_channel(&m.channel) {
        return Err("manifest channel must be 'stable' or 'canary'".into());
    }
    if m.release_seq == 0 {
        return Err("manifest release_seq must be >= 1".into());
    }
    if !is_valid_ident(&m.version, 128) {
        return Err("invalid manifest version".into());
    }
    if !is_valid_ident(&m.git_sha, 64) {
        return Err("invalid manifest git_sha".into());
    }
    if m.target_os != "linux" {
        return Err("manifest target_os must be 'linux'".into());
    }
    if !is_valid_arch(&m.target_arch) {
        return Err("manifest target_arch must be 'x86_64' or 'aarch64'".into());
    }
    if !is_valid_ident(&m.abi_floor, 64) {
        return Err("invalid manifest abi_floor".into());
    }
    if m.size == 0 || m.size > MAX_RELEASE_BINARY_BYTES {
        return Err("manifest binary size out of allowed bounds (1..128 MiB)".into());
    }
    if !is_lower_hex(&m.sha256, 64) {
        return Err("manifest sha256 must be 64 lowercase hex characters".into());
    }
    if m.min_state_schema == 0 || m.max_state_schema < m.min_state_schema {
        return Err("invalid manifest state schema bounds".into());
    }
    if m.min_holder_rev == 0 {
        return Err("manifest min_holder_rev must be >= 1".into());
    }
    if m.issued_at_ms == 0 || m.expires_at_ms <= m.issued_at_ms {
        return Err("invalid manifest issued_at_ms / expires_at_ms".into());
    }
    if !is_valid_key_id(&m.key_id) {
        return Err("invalid manifest key_id".into());
    }
    if require_sig && !is_lower_hex(&m.ed25519_sig, 128) {
        return Err("manifest ed25519_sig must be 128 lowercase hex characters".into());
    }
    Ok(())
}

pub fn parse_release_manifest(manifest_json: &str) -> Result<ReleaseManifest, String> {
    if manifest_json.is_empty() || manifest_json.len() > MAX_MANIFEST_BYTES {
        return Err("manifest JSON empty or exceeds 64 KiB limit".into());
    }
    let parsed = parse_json_strict(manifest_json, MAX_MANIFEST_BYTES, 32);
    if !parsed.ok {
        return Err(parsed.error);
    }
    let obj = parsed
        .value
        .as_object()
        .ok_or_else(|| "manifest JSON root must be an object".to_string())?;
    const ALLOWED: &[&str] = &[
        "schema_version",
        "product",
        "channel",
        "release_seq",
        "version",
        "git_sha",
        "target_os",
        "target_arch",
        "abi_floor",
        "size",
        "sha256",
        "min_state_schema",
        "max_state_schema",
        "min_holder_rev",
        "issued_at_ms",
        "expires_at_ms",
        "key_id",
        "ed25519_sig",
    ];
    for k in obj.keys() {
        if !ALLOWED.contains(&k.as_str()) {
            return Err(format!("unexpected field in manifest JSON: {k}"));
        }
    }
    let req_str = |name: &str| -> Result<String, String> {
        obj.get(name)
            .and_then(|v| v.as_str())
            .map(String::from)
            .ok_or_else(|| format!("missing or non-string field: {name}"))
    };
    let req_u64 = |name: &str| -> Result<u64, String> {
        obj.get(name)
            .and_then(|v| v.as_u64())
            .ok_or_else(|| format!("missing or non-unsigned-integer field: {name}"))
    };
    let req_u32 = |name: &str| -> Result<u32, String> {
        let v = req_u64(name)?;
        u32::try_from(v).map_err(|_| format!("uint32 field out of range: {name}"))
    };

    let m = ReleaseManifest {
        schema_version: req_u32("schema_version")?,
        product: req_str("product")?,
        channel: req_str("channel")?,
        release_seq: req_u64("release_seq")?,
        version: req_str("version")?,
        git_sha: req_str("git_sha")?,
        target_os: req_str("target_os")?,
        target_arch: req_str("target_arch")?,
        abi_floor: req_str("abi_floor")?,
        size: req_u64("size")?,
        sha256: req_str("sha256")?,
        min_state_schema: req_u32("min_state_schema")?,
        max_state_schema: req_u32("max_state_schema")?,
        min_holder_rev: req_u32("min_holder_rev")?,
        issued_at_ms: req_u64("issued_at_ms")?,
        expires_at_ms: req_u64("expires_at_ms")?,
        key_id: req_str("key_id")?,
        ed25519_sig: req_str("ed25519_sig")?,
    };
    validate_manifest_fields(&m, true)?;
    Ok(m)
}

pub fn sign_release_binary(
    binary_path: impl AsRef<Path>,
    priv_key_pem: &str,
    key_id: &str,
    params: &ReleaseSignParams,
) -> Result<SignedRelease, Problem> {
    let digest = hash_file_streaming(binary_path, MAX_RELEASE_BINARY_BYTES)?;
    let mut m = ReleaseManifest {
        schema_version: RELEASE_MANIFEST_SCHEMA_VERSION,
        product: RELEASE_PRODUCT.to_string(),
        channel: params.channel.clone(),
        release_seq: params.release_seq,
        version: params.version.clone(),
        git_sha: params.git_sha.clone(),
        target_os: if params.target_os.is_empty() {
            current_target_os().to_string()
        } else {
            params.target_os.clone()
        },
        target_arch: if params.target_arch.is_empty() {
            current_target_arch().to_string()
        } else {
            params.target_arch.clone()
        },
        abi_floor: params.abi_floor.clone(),
        size: digest.size,
        sha256: digest.sha256_hex,
        min_state_schema: params.min_state_schema,
        max_state_schema: params.max_state_schema,
        min_holder_rev: params.min_holder_rev,
        issued_at_ms: params.issued_at_ms,
        expires_at_ms: params.expires_at_ms,
        key_id: key_id.to_string(),
        ed25519_sig: String::new(),
    };
    validate_manifest_fields(&m, false)
        .map_err(|e| Problem::invalid(format!("invalid release sign params: {e}")))?;
    let unsigned = canonical_unsigned_manifest_json(&m);
    let signer = HostIdentity {
        state_dir: PathBuf::new(),
        host_label: String::new(),
        private_key_pem: priv_key_pem.to_string(),
        public_key_pem: String::new(),
        cert_pem: String::new(),
        fingerprint_hex: String::new(),
    };
    let sig = signer.ed25519_sign(RELEASE_MANIFEST_DOMAIN, unsigned.as_bytes())?;
    m.ed25519_sig = hex_encode(&sig);
    let canonical_json = canonical_signed_manifest_json(&m);
    Ok(SignedRelease {
        manifest: m,
        canonical_json,
    })
}

#[derive(Debug, Clone)]
pub struct ManifestVerifyResult {
    pub ok: bool,
    pub error: String,
    pub manifest: Option<ReleaseManifest>,
}

pub fn verify_manifest_stateless(
    manifest_json: &str,
    trusted_keys: &TrustedReleaseKeys,
    host_caps: &HostReleaseCaps,
    now_ms: u64,
) -> ManifestVerifyResult {
    let err = |msg: String| ManifestVerifyResult {
        ok: false,
        error: msg,
        manifest: None,
    };
    let m = match parse_release_manifest(manifest_json) {
        Ok(m) => m,
        Err(e) => return err(e),
    };
    if m.target_os != host_caps.target_os {
        return err(format!(
            "manifest target_os mismatch: manifest={} host={}",
            m.target_os, host_caps.target_os
        ));
    }
    if m.target_arch != host_caps.target_arch {
        return err(format!(
            "manifest target_arch mismatch: manifest={} host={}",
            m.target_arch, host_caps.target_arch
        ));
    }
    if host_caps.state_schema < m.min_state_schema || host_caps.state_schema > m.max_state_schema {
        return err(format!(
            "manifest incompatible with host state_schema={} (supported {}..{})",
            host_caps.state_schema, m.min_state_schema, m.max_state_schema
        ));
    }
    if m.min_holder_rev > host_caps.oldest_holder_rev {
        return err(format!(
            "manifest requires min_holder_rev={} > host oldest_holder_rev={}",
            m.min_holder_rev, host_caps.oldest_holder_rev
        ));
    }
    if now_ms >= m.expires_at_ms {
        return err("manifest expired".into());
    }
    if m.issued_at_ms > now_ms && (m.issued_at_ms - now_ms) > RELEASE_MAX_CLOCK_SKEW_MS {
        return err("manifest issued_at_ms is too far in the future".into());
    }
    let Some(pub_pem) = trusted_keys.find_key(&m.key_id) else {
        return err(format!("unknown or untrusted release key_id: {}", m.key_id));
    };
    let Some(sig_bytes) = hex_decode(&m.ed25519_sig).filter(|b| b.len() == 64) else {
        return err("malformed ed25519_sig hex".into());
    };
    let unsigned = canonical_unsigned_manifest_json(&m);
    if !HostIdentity::ed25519_verify(
        pub_pem,
        RELEASE_MANIFEST_DOMAIN,
        unsigned.as_bytes(),
        &sig_bytes,
    ) {
        return err("Ed25519 signature verification failed".into());
    }
    ManifestVerifyResult {
        ok: true,
        error: String::new(),
        manifest: Some(m),
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct QuarantineRecord {
    pub sha256: String,
    pub reason: String,
    pub quarantined_at_ms: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TrustHistoryEvent {
    pub ts_ms: u64,
    pub action: String,
    pub sha256: String,
    pub release_seq: u64,
    pub version: String,
    pub detail: String,
}

#[derive(Default)]
struct TrustInner {
    highest_seq: BTreeMap<String, u64>,
    quarantined: BTreeMap<String, QuarantineRecord>,
    history: Vec<TrustHistoryEvent>,
    /// Identity of the file this was read from: modification time, size and
    /// inode. `None` when there was no file.
    stamp: Option<(i128, u64, u64)>,
    /// Top-level fields this version does not know. They are written back
    /// unchanged, so another version's or an operator's data survives.
    extra: Map<String, Value>,
}

impl TrustInner {
    fn to_json(&self) -> Value {
        let jseq: Map<String, Value> = self
            .highest_seq
            .iter()
            .map(|(k, &v)| (k.clone(), json!(v)))
            .collect();
        let jq: Map<String, Value> = self
            .quarantined
            .iter()
            .map(|(sha, rec)| {
                (
                    sha.clone(),
                    json!({
                        "reason": rec.reason,
                        "quarantined_at_ms": rec.quarantined_at_ms,
                    }),
                )
            })
            .collect();
        let jh: Vec<Value> = self
            .history
            .iter()
            .map(|ev| {
                json!({
                    "ts_ms": ev.ts_ms,
                    "action": ev.action,
                    "sha256": ev.sha256,
                    "release_seq": ev.release_seq,
                    "version": ev.version,
                    "detail": ev.detail,
                })
            })
            .collect();
        let mut doc = json!({
            "schema_version": RELEASE_TRUST_SCHEMA_VERSION,
            "highest_accepted_seq": Value::Object(jseq),
            "quarantined": Value::Object(jq),
            "history": jh,
        });
        if let Some(obj) = doc.as_object_mut() {
            for (key, value) in &self.extra {
                obj.entry(key.clone()).or_insert_with(|| value.clone());
            }
        }
        doc
    }

    fn append_history(&mut self, ev: TrustHistoryEvent) {
        self.history.push(ev);
        if self.history.len() > RELEASE_TRUST_HISTORY_LIMIT {
            let excess = self.history.len() - RELEASE_TRUST_HISTORY_LIMIT;
            self.history.drain(..excess);
        }
    }
}

pub struct ReleaseTrustStore {
    state_dir: PathBuf,
    inner: Mutex<TrustInner>,
}

impl ReleaseTrustStore {
    pub fn new(state_dir: impl AsRef<Path>) -> Result<Self, Problem> {
        let p = state_dir.as_ref().to_path_buf();
        if p.as_os_str().is_empty() {
            return Err(Problem::invalid("state_dir must not be empty"));
        }
        Ok(Self {
            state_dir: p,
            inner: Mutex::new(TrustInner::default()),
        })
    }

    pub fn open(state_dir: impl AsRef<Path>) -> Result<Self, Problem> {
        let store = Self::new(state_dir)?;
        store.load()?;
        Ok(store)
    }

    pub fn path(&self) -> PathBuf {
        self.state_dir.join("update_trust.json")
    }

    /// Replace what is in memory with what is on disk. On any error the
    /// state in memory is left as it was.
    pub fn load(&self) -> Result<(), Problem> {
        let fresh = self.read_file()?;
        *self.inner.lock().unwrap() = fresh;
        Ok(())
    }

    fn file_stamp(&self) -> Option<(i128, u64, u64)> {
        let meta = fs::symlink_metadata(self.path()).ok()?;
        let mtime = i128::from(meta.mtime()) * 1_000_000_000 + i128::from(meta.mtime_nsec());
        Some((mtime, meta.size(), meta.ino()))
    }

    /// Pick up a change another process made to the file. The updater
    /// writes it while the daemon runs. A file that cannot be read keeps
    /// the last state that could.
    fn refresh(&self) {
        let stamp = self.file_stamp();
        if self.inner.lock().unwrap().stamp == stamp {
            return;
        }
        if let Err(e) = self.load() {
            crate::log_warn("release", &format!("update_trust.json not reloaded: {}", e.message));
        }
    }

    /// Hold the lock that serialises changes to the file across processes.
    fn lock_for_update(&self) -> Result<fs::File, Problem> {
        private_directory(&self.state_dir)?;
        let path = self.state_dir.join("update_trust.lock");
        let file = OpenOptions::new()
            .create(true)
            .truncate(false)
            .write(true)
            .mode(0o600)
            .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW)
            .open(&path)
            .map_err(|e| Problem::io(format!("open {}: {e}", path.display())))?;
        if unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX) } != 0 {
            return Err(Problem::io(format!(
                "lock {}: {}",
                path.display(),
                io::Error::last_os_error()
            )));
        }
        Ok(file)
    }

    /// Change the file: read what is there now, apply `change`, write it
    /// back, all under the lock. Nothing is written if the file on disk
    /// cannot be read, so a damaged file is never replaced by a partial one.
    fn update(&self, change: impl FnOnce(&mut TrustInner)) -> Result<(), Problem> {
        let _lock = self.lock_for_update()?;
        let mut fresh = self.read_file()?;
        change(&mut fresh);
        self.save_locked(&fresh)?;
        fresh.stamp = self.file_stamp();
        *self.inner.lock().unwrap() = fresh;
        Ok(())
    }

    fn read_file(&self) -> Result<TrustInner, Problem> {
        let mut inner = TrustInner {
            stamp: self.file_stamp(),
            ..Default::default()
        };
        let Some(raw) = read_regular_bounded(&self.path(), MAX_TRUST_FILE_BYTES)? else {
            inner.stamp = None;
            return Ok(inner);
        };
        let parsed = parse_json_strict(&raw, MAX_TRUST_FILE_BYTES, 32);
        if !parsed.ok || !parsed.value.is_object() {
            return Err(Problem::invalid(format!(
                "corrupt update_trust.json: {}",
                if parsed.error.is_empty() {
                    "root must be object"
                } else {
                    &parsed.error
                }
            )));
        }
        let obj = parsed.value.as_object().unwrap();
        for (key, value) in obj {
            if !matches!(
                key.as_str(),
                "schema_version" | "highest_accepted_seq" | "quarantined" | "history"
            ) {
                inner.extra.insert(key.clone(), value.clone());
            }
        }
        if let Some(sv) = obj.get("schema_version") {
            if sv.as_u64() != Some(RELEASE_TRUST_SCHEMA_VERSION as u64) {
                return Err(Problem::new(
                    ErrorCode::Version,
                    "unsupported update_trust.json schema_version",
                ));
            }
        }
        if let Some(jseq) = obj.get("highest_accepted_seq") {
            let map = jseq.as_object().ok_or_else(|| {
                Problem::invalid("update_trust.json highest_accepted_seq must be object")
            })?;
            for (ch, v) in map {
                let seq = v.as_u64().ok_or_else(|| {
                    Problem::invalid("update_trust.json seq must be unsigned integer")
                })?;
                inner.highest_seq.insert(ch.clone(), seq);
            }
        }
        if let Some(jq) = obj.get("quarantined") {
            let map = jq.as_object().ok_or_else(|| {
                Problem::invalid("update_trust.json quarantined must be object")
            })?;
            for (sha, v) in map {
                let qobj = v.as_object().filter(|_| is_lower_hex(sha, 64)).ok_or_else(|| {
                    Problem::invalid("invalid quarantined entry in update_trust.json")
                })?;
                let reason = qobj
                    .get("reason")
                    .and_then(|x| x.as_str())
                    .ok_or_else(|| Problem::invalid("invalid quarantined entry: reason"))?
                    .to_string();
                let quarantined_at_ms = qobj
                    .get("quarantined_at_ms")
                    .and_then(|x| x.as_u64())
                    .ok_or_else(|| {
                        Problem::invalid("invalid quarantined entry: quarantined_at_ms")
                    })?;
                inner.quarantined.insert(
                    sha.clone(),
                    QuarantineRecord {
                        sha256: sha.clone(),
                        reason,
                        quarantined_at_ms,
                    },
                );
            }
        }
        if let Some(jh) = obj.get("history") {
            let arr = jh.as_array().ok_or_else(|| {
                Problem::invalid("update_trust.json history must be array")
            })?;
            for item in arr {
                let hobj = item.as_object().ok_or_else(|| {
                    Problem::invalid("update_trust.json history entry must be object")
                })?;
                inner.history.push(TrustHistoryEvent {
                    ts_ms: hobj
                        .get("ts_ms")
                        .and_then(|v| v.as_u64())
                        .ok_or_else(|| Problem::invalid("history entry missing ts_ms"))?,
                    action: hobj
                        .get("action")
                        .and_then(|v| v.as_str())
                        .ok_or_else(|| Problem::invalid("history entry missing action"))?
                        .to_string(),
                    sha256: hobj
                        .get("sha256")
                        .and_then(|v| v.as_str())
                        .ok_or_else(|| Problem::invalid("history entry missing sha256"))?
                        .to_string(),
                    release_seq: hobj
                        .get("release_seq")
                        .and_then(|v| v.as_u64())
                        .ok_or_else(|| Problem::invalid("history entry missing release_seq"))?,
                    version: hobj
                        .get("version")
                        .and_then(|v| v.as_str())
                        .ok_or_else(|| Problem::invalid("history entry missing version"))?
                        .to_string(),
                    detail: hobj
                        .get("detail")
                        .and_then(|v| v.as_str())
                        .ok_or_else(|| Problem::invalid("history entry missing detail"))?
                        .to_string(),
                });
            }
            if inner.history.len() > RELEASE_TRUST_HISTORY_LIMIT {
                let excess = inner.history.len() - RELEASE_TRUST_HISTORY_LIMIT;
                inner.history.drain(..excess);
            }
        }
        Ok(inner)
    }

    fn save_locked(&self, inner: &TrustInner) -> Result<(), Problem> {
        private_directory(&self.state_dir)?;
        let mut s = serde_json::to_string_pretty(&inner.to_json())
            .map_err(|e| Problem::io(format!("serialize update_trust.json: {e}")))?;
        s.push('\n');
        write_file_atomic_mode(&self.path(), s.as_bytes(), 0o600)
    }

    pub fn save(&self) -> Result<(), Problem> {
        let inner = self.inner.lock().unwrap();
        self.save_locked(&inner)
    }

    pub fn verify_manifest(
        &self,
        manifest_json: &str,
        trusted_keys: &TrustedReleaseKeys,
        host_caps: &HostReleaseCaps,
        now_ms: u64,
        allow_same_seq: bool,
    ) -> ManifestVerifyResult {
        let mut res = verify_manifest_stateless(manifest_json, trusted_keys, host_caps, now_ms);
        if !res.ok {
            return res;
        }
        let m = res.manifest.as_ref().unwrap();
        self.refresh();
        let inner = self.inner.lock().unwrap();
        if let Some(q) = inner.quarantined.get(&m.sha256) {
            res.ok = false;
            res.error = format!("release sha256 is quarantined: {}", q.reason);
            res.manifest = None;
            return res;
        }
        let hi = inner.highest_seq.get(&m.channel).copied().unwrap_or(0);
        let seq_ok = if allow_same_seq {
            m.release_seq >= hi
        } else {
            m.release_seq > hi
        };
        if !seq_ok {
            res.ok = false;
            res.error = format!(
                "manifest release_seq downgrade rejected: got {}, highest accepted for {} is {hi}",
                m.release_seq, m.channel
            );
            res.manifest = None;
            return res;
        }
        res
    }

    pub fn record_accepted(
        &self,
        manifest: &ReleaseManifest,
        now_ms: u64,
        detail: &str,
    ) -> Result<(), Problem> {
        validate_manifest_fields(manifest, true)
            .map_err(|e| Problem::invalid(format!("cannot record invalid manifest: {e}")))?;
        self.update(|inner| {
            let cur = inner.highest_seq.entry(manifest.channel.clone()).or_insert(0);
            if manifest.release_seq > *cur {
                *cur = manifest.release_seq;
            }
            inner.append_history(TrustHistoryEvent {
                ts_ms: now_ms,
                action: "accepted".into(),
                sha256: manifest.sha256.clone(),
                release_seq: manifest.release_seq,
                version: manifest.version.clone(),
                detail: detail.to_string(),
            });
        })
    }

    pub fn quarantine_sha256(
        &self,
        sha256: &str,
        reason: &str,
        now_ms: u64,
        release_seq: u64,
        version: &str,
    ) -> Result<(), Problem> {
        if !is_lower_hex(sha256, 64) {
            return Err(Problem::invalid(
                "quarantine sha256 must be 64 lowercase hex chars",
            ));
        }
        if !valid_utf8(reason.as_bytes()) || reason.len() > 1024 {
            return Err(Problem::invalid("invalid quarantine reason"));
        }
        self.update(|inner| {
            inner.quarantined.insert(
                sha256.to_string(),
                QuarantineRecord {
                    sha256: sha256.to_string(),
                    reason: reason.to_string(),
                    quarantined_at_ms: now_ms,
                },
            );
            inner.append_history(TrustHistoryEvent {
                ts_ms: now_ms,
                action: "quarantined".into(),
                sha256: sha256.to_string(),
                release_seq,
                version: version.to_string(),
                detail: reason.to_string(),
            });
        })
    }

    /// Lift a quarantine, so the build may be applied again. Returns
    /// whether it was quarantined.
    pub fn release_quarantine(
        &self,
        sha256: &str,
        reason: &str,
        now_ms: u64,
    ) -> Result<bool, Problem> {
        if !valid_utf8(reason.as_bytes()) || reason.len() > 1024 {
            return Err(Problem::invalid("invalid reason"));
        }
        let mut was = false;
        self.update(|inner| {
            was = inner.quarantined.remove(sha256).is_some();
            if was {
                inner.append_history(TrustHistoryEvent {
                    ts_ms: now_ms,
                    action: "unquarantined".into(),
                    sha256: sha256.to_string(),
                    release_seq: 0,
                    version: String::new(),
                    detail: reason.to_string(),
                });
            }
        })?;
        Ok(was)
    }

    pub fn is_quarantined(&self, sha256: &str) -> bool {
        self.refresh();
        self.inner.lock().unwrap().quarantined.contains_key(sha256)
    }

    pub fn quarantine_info(&self, sha256: &str) -> Option<QuarantineRecord> {
        self.refresh();
        self.inner.lock().unwrap().quarantined.get(sha256).cloned()
    }

    pub fn highest_accepted_seq(&self, channel: &str) -> u64 {
        self.refresh();
        self.inner
            .lock()
            .unwrap()
            .highest_seq
            .get(channel)
            .copied()
            .unwrap_or(0)
    }

    pub fn history(&self) -> Vec<TrustHistoryEvent> {
        self.inner.lock().unwrap().history.clone()
    }

    pub fn status_json(&self) -> String {
        self.inner.lock().unwrap().to_json().to_string()
    }

    pub fn status_value(&self) -> Value {
        self.inner.lock().unwrap().to_json()
    }
}

#[derive(Debug, Clone)]
pub struct ReleaseChunk {
    pub offset: u64,
    pub total_size: u64,
    pub eof: bool,
    pub data: Vec<u8>,
}

#[derive(Debug, Clone)]
pub struct CachedRelease {
    pub manifest: ReleaseManifest,
    pub binary_path: PathBuf,
    pub manifest_path: PathBuf,
    pub total_bytes: u64,
    pub mtime_ms: u64,
}

struct DownloadSession {
    expected_size: u64,
    part_path: PathBuf,
    intervals: Vec<(u64, u64)>,
}

impl DownloadSession {
    fn add_interval(&mut self, start: u64, end: u64) {
        if start >= end {
            return;
        }
        self.intervals.push((start, end));
        self.intervals.sort_unstable();
        let mut merged: Vec<(u64, u64)> = Vec::with_capacity(self.intervals.len());
        for iv in &self.intervals {
            if let Some(last) = merged.last_mut() {
                if iv.0 <= last.1 {
                    last.1 = last.1.max(iv.1);
                    continue;
                }
            }
            merged.push(*iv);
        }
        self.intervals = merged;
    }

    fn is_complete(&self) -> bool {
        self.intervals.len() == 1
            && self.intervals[0].0 == 0
            && self.intervals[0].1 == self.expected_size
    }
}

struct CacheEntryMeta {
    entry: CachedRelease,
    mtime_ns: u64,
}

struct CacheInner {
    active_sha256: String,
    downloads: BTreeMap<String, DownloadSession>,
}

pub struct ReleaseCache {
    state_dir: PathBuf,
    max_bytes: u64,
    inner: Mutex<CacheInner>,
}

impl ReleaseCache {
    pub fn new(state_dir: impl AsRef<Path>, max_bytes: u64) -> Result<Self, Problem> {
        let p = state_dir.as_ref().to_path_buf();
        if p.as_os_str().is_empty() {
            return Err(Problem::invalid("state_dir must not be empty"));
        }
        if max_bytes == 0 {
            return Err(Problem::invalid("release cache max_bytes must be > 0"));
        }
        Ok(Self {
            state_dir: p,
            max_bytes,
            inner: Mutex::new(CacheInner {
                active_sha256: String::new(),
                downloads: BTreeMap::new(),
            }),
        })
    }

    pub fn cache_dir(&self) -> PathBuf {
        self.state_dir.join("updates").join("cache")
    }
    fn downloads_dir(&self) -> PathBuf {
        self.state_dir.join("updates").join("downloads")
    }
    fn entry_dir(&self, sha: &str) -> PathBuf {
        self.cache_dir().join(sha)
    }
    fn part_file(&self, sha: &str) -> PathBuf {
        self.downloads_dir().join(format!("{sha}.part"))
    }
    pub fn max_bytes(&self) -> u64 {
        self.max_bytes
    }

    fn ensure_dirs(&self) -> Result<(), Problem> {
        private_directory(&self.state_dir)?;
        fs::create_dir_all(self.cache_dir())
            .map_err(|e| Problem::io(format!("create release cache dir: {e}")))?;
        fs::create_dir_all(self.downloads_dir())
            .map_err(|e| Problem::io(format!("create release downloads dir: {e}")))?;
        Ok(())
    }

    fn available_locked(&self, sha: &str) -> bool {
        match fs::symlink_metadata(self.entry_dir(sha).join(".pending")) {
            Ok(_) => false,
            Err(e) => e.kind() == io::ErrorKind::NotFound,
        }
    }

    fn inspect_entry(&self, dir: &Path, expected_sha: &str) -> Option<CacheEntryMeta> {
        if !is_lower_hex(expected_sha, 64) {
            return None;
        }
        let manifest_path = dir.join("manifest.json");
        let binary_path = dir.join("side2d.bin");
        let mst = fs::symlink_metadata(&manifest_path).ok()?;
        let bst = fs::symlink_metadata(&binary_path).ok()?;
        if !mst.file_type().is_file() || !bst.file_type().is_file() {
            return None;
        }
        let raw = read_regular_bounded(&manifest_path, MAX_MANIFEST_BYTES).ok()??;
        let manifest = parse_release_manifest(&raw).ok()?;
        if manifest.sha256 != expected_sha || bst.size() != manifest.size {
            return None;
        }
        let mtime_sec = mst.mtime().max(0) as u64;
        let mtime_nsec = mst.mtime_nsec().max(0) as u64;
        let mtime_ns = mtime_sec
            .saturating_mul(1_000_000_000)
            .saturating_add(mtime_nsec);
        let mtime_ms = mtime_sec
            .saturating_mul(1_000)
            .saturating_add(mtime_nsec / 1_000_000);
        Some(CacheEntryMeta {
            entry: CachedRelease {
                manifest,
                binary_path,
                manifest_path,
                total_bytes: bst.size() + mst.size(),
                mtime_ms,
            },
            mtime_ns,
        })
    }

    fn scan_entries(&self) -> Vec<CacheEntryMeta> {
        let mut out = Vec::new();
        let Ok(rd) = fs::read_dir(self.cache_dir()) else {
            return out;
        };
        for item in rd.flatten() {
            let path = item.path();
            if !path.is_dir() {
                continue;
            }
            let name = item.file_name().to_string_lossy().into_owned();
            if !is_lower_hex(&name, 64) {
                continue;
            }
            if let Some(meta) = self.inspect_entry(&path, &name) {
                out.push(meta);
            }
        }
        out
    }

    fn evict_for_space(
        &self,
        active_sha: &str,
        incoming_bytes: u64,
        protected_sha: &str,
    ) -> Result<(), Problem> {
        if incoming_bytes > self.max_bytes {
            return Err(Problem::limit("release size exceeds release cache disk cap"));
        }
        let entries = self.scan_entries();
        let mut total = 0u64;
        let mut existing_protected = 0u64;
        for e in &entries {
            total += e.entry.total_bytes;
            if e.entry.manifest.sha256 == protected_sha {
                existing_protected = e.entry.total_bytes;
            }
        }
        let mut effective = total.saturating_sub(existing_protected);
        if effective + incoming_bytes <= self.max_bytes {
            return Ok(());
        }
        let mut evictable: Vec<CacheEntryMeta> = entries
            .into_iter()
            .filter(|e| {
                e.entry.manifest.sha256 != protected_sha
                    && (active_sha.is_empty() || e.entry.manifest.sha256 != active_sha)
            })
            .collect();
        evictable.sort_by(|a, b| {
            a.mtime_ns
                .cmp(&b.mtime_ns)
                .then_with(|| a.entry.manifest.release_seq.cmp(&b.entry.manifest.release_seq))
                .then_with(|| a.entry.manifest.sha256.cmp(&b.entry.manifest.sha256))
        });

        for victim in evictable {
            if effective + incoming_bytes <= self.max_bytes {
                break;
            }
            if fs::remove_dir_all(self.entry_dir(&victim.entry.manifest.sha256)).is_ok() {
                effective = effective.saturating_sub(victim.entry.total_bytes);
            }
        }
        if effective + incoming_bytes > self.max_bytes {
            return Err(Problem::limit(
                "release cache disk cap exceeded (active release pinned)",
            ));
        }
        Ok(())
    }

    fn promote_staged_dir(&self, stage_dir: &Path, final_dir: &Path) -> Result<(), Problem> {
        let mut backup_dir: Option<PathBuf> = None;
        if final_dir.exists() {
            let bak = self.cache_dir().join(format!(".old-{}", random_hex(6)));
            if let Err(e) = fs::rename(final_dir, &bak) {
                let _ = fs::remove_dir_all(stage_dir);
                return Err(Problem::io(format!("move aside existing cache entry: {e}")));
            }
            backup_dir = Some(bak);
        }
        if let Err(e) = fs::rename(stage_dir, final_dir) {
            if let Some(bak) = backup_dir.as_ref() {
                let _ = fs::rename(bak, final_dir);
            }
            let _ = fs::remove_dir_all(stage_dir);
            return Err(Problem::io(format!("promote staged release into cache: {e}")));
        }
        if let Some(bak) = backup_dir {
            let _ = fs::remove_dir_all(bak);
        }
        Ok(())
    }

    pub fn total_cached_bytes(&self) -> u64 {
        let _lock = self.inner.lock().unwrap();
        self.scan_entries().iter().map(|e| e.entry.total_bytes).sum()
    }

    pub fn set_active_sha256(&self, sha256: String) -> Result<(), Problem> {
        if !sha256.is_empty() && !is_lower_hex(&sha256, 64) {
            return Err(Problem::invalid(
                "active sha256 must be empty or 64 lowercase hex chars",
            ));
        }
        self.inner.lock().unwrap().active_sha256 = sha256;
        Ok(())
    }

    pub fn active_sha256(&self) -> String {
        self.inner.lock().unwrap().active_sha256.clone()
    }

    #[allow(clippy::too_many_arguments)]
    pub fn publish_local(
        &self,
        binary_path: impl AsRef<Path>,
        manifest_json: &str,
        trusted_keys: &TrustedReleaseKeys,
        host_caps: &HostReleaseCaps,
        now_ms: u64,
        trust_store: Option<&ReleaseTrustStore>,
        allow_same_seq: bool,
        defer_publication: bool,
    ) -> Result<ReleaseManifest, Problem> {
        let vr = match trust_store {
            Some(ts) => {
                ts.verify_manifest(manifest_json, trusted_keys, host_caps, now_ms, allow_same_seq)
            }
            None => verify_manifest_stateless(manifest_json, trusted_keys, host_caps, now_ms),
        };
        if !vr.ok {
            return Err(Problem::invalid(format!(
                "release manifest verification failed: {}",
                vr.error
            )));
        }
        let manifest = vr.manifest.unwrap();
        let canonical = format!("{}\n", canonical_signed_manifest_json(&manifest));

        let bin_p = binary_path.as_ref();
        let mut src = OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_CLOEXEC | libc::O_NONBLOCK)
            .open(bin_p)
            .map_err(|e| Problem::io(format!("open binary {}: {e}", bin_p.display())))?;
        let st = src
            .metadata()
            .map_err(|e| Problem::io(format!("fstat {}: {e}", bin_p.display())))?;
        if !st.file_type().is_file() {
            return Err(Problem::invalid("binary_path must be a regular file"));
        }
        if st.size() != manifest.size {
            return Err(Problem::invalid(
                "binary file size does not match manifest size",
            ));
        }

        let inner = self.inner.lock().unwrap();
        self.ensure_dirs()?;
        self.evict_for_space(
            &inner.active_sha256,
            manifest.size + canonical.len() as u64,
            &manifest.sha256,
        )?;

        let stage_dir = self.cache_dir().join(format!(
            ".stage-{}-{}",
            &manifest.sha256[..12],
            random_hex(6)
        ));
        fs::create_dir_all(&stage_dir)
            .map_err(|e| Problem::io(format!("create staging dir: {e}")))?;

        let result = (|| -> Result<(), Problem> {
            let staged_bin = stage_dir.join("side2d.bin");
            let mut dst = OpenOptions::new()
                .write(true)
                .create_new(true)
                .mode(0o755)
                .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW)
                .open(&staged_bin)
                .map_err(|e| Problem::io(format!("create staged binary: {e}")))?;

            let mut hasher = Sha256::new();
            let mut buf = [0u8; 65536];
            let mut total = 0u64;
            loop {
                let n = src
                    .read(&mut buf)
                    .map_err(|e| Problem::io(format!("read {}: {e}", bin_p.display())))?;
                if n == 0 {
                    break;
                }
                total += n as u64;
                if total > MAX_RELEASE_BINARY_BYTES {
                    return Err(Problem::limit("release binary grew past size limit"));
                }
                hasher.update(&buf[..n]);
                dst.write_all(&buf[..n])
                    .map_err(|e| Problem::io(format!("write staged binary: {e}")))?;
            }
            let sha = hex_encode(&hasher.finalize());
            if total != manifest.size || sha != manifest.sha256 {
                return Err(Problem::invalid(
                    "binary SHA-256 or size mismatch against manifest",
                ));
            }
            fs::set_permissions(&staged_bin, fs::Permissions::from_mode(0o755))
                .map_err(|e| Problem::io(format!("chmod staged binary 0755: {e}")))?;
            dst.sync_all()
                .map_err(|e| Problem::io(format!("fsync staged binary: {e}")))?;
            drop(dst);

            if defer_publication {
                write_file_atomic_mode(&stage_dir.join(".pending"), b"", 0o600)?;
            }
            write_file_atomic_mode(&stage_dir.join("manifest.json"), canonical.as_bytes(), 0o644)?;
            self.promote_staged_dir(&stage_dir, &self.entry_dir(&manifest.sha256))
        })();

        if let Err(e) = result {
            let _ = fs::remove_dir_all(&stage_dir);
            return Err(e);
        }
        Ok(manifest)
    }

    pub fn make_available(&self, accepted: &ReleaseManifest) -> Result<(), Problem> {
        if !is_lower_hex(&accepted.sha256, 64) {
            return Err(Problem::invalid("invalid release sha256"));
        }
        let _lock = self.inner.lock().unwrap();
        let dir = self.entry_dir(&accepted.sha256);
        let Some(meta) = self.inspect_entry(&dir, &accepted.sha256) else {
            return Err(Problem::invalid("cached release changed before acceptance"));
        };
        if canonical_signed_manifest_json(&meta.entry.manifest)
            != canonical_signed_manifest_json(accepted)
        {
            return Err(Problem::invalid("cached release changed before acceptance"));
        }
        match fs::remove_file(dir.join(".pending")) {
            Ok(()) => Ok(()),
            Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(()),
            Err(_) => Err(Problem::io("cannot mark cached release available")),
        }
    }

    pub fn read_chunk(
        &self,
        sha256: &str,
        offset: u64,
        max_bytes: usize,
    ) -> Result<ReleaseChunk, Problem> {
        if !is_lower_hex(sha256, 64) {
            return Err(Problem::invalid("invalid release sha256"));
        }
        let clamped = max_bytes.min(MAX_RELEASE_CHUNK_BYTES);
        let bin_path = self.entry_dir(sha256).join("side2d.bin");
        let file = {
            let _lock = self.inner.lock().unwrap();
            if !self.available_locked(sha256) {
                return Err(Problem::missing("release pending acceptance"));
            }
            match OpenOptions::new()
                .read(true)
                .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW | libc::O_NONBLOCK)
                .open(&bin_path)
            {
                Ok(f) => f,
                Err(e) if e.kind() == io::ErrorKind::NotFound => {
                    return Err(Problem::missing("cached release not found"));
                }
                Err(e) => return Err(Problem::io(format!("open cached binary: {e}"))),
            }
        };
        let st = file
            .metadata()
            .map_err(|e| Problem::io(format!("fstat cached binary: {e}")))?;
        if !st.file_type().is_file() {
            return Err(Problem::invalid("cached release binary is not a file"));
        }
        let total_size = st.size();
        if offset > total_size {
            return Err(Problem::invalid("read_chunk offset exceeds binary size"));
        }
        let to_read = (total_size - offset).min(clamped as u64) as usize;
        let mut data = vec![0u8; to_read];
        let mut got = 0usize;
        while got < to_read {
            let n = file
                .read_at(&mut data[got..], offset + got as u64)
                .map_err(|e| Problem::io(format!("pread cached binary: {e}")))?;
            if n == 0 {
                break;
            }
            got += n;
        }
        data.truncate(got);
        Ok(ReleaseChunk {
            offset,
            total_size,
            eof: offset + got as u64 >= total_size,
            data,
        })
    }

    pub fn begin_download(&self, sha256: &str, expected_size: u64) -> Result<(), Problem> {
        if !is_lower_hex(sha256, 64) {
            return Err(Problem::invalid("invalid download sha256"));
        }
        if expected_size == 0 || expected_size > MAX_RELEASE_BINARY_BYTES {
            return Err(Problem::limit("download expected_size out of allowed bounds"));
        }
        let mut inner = self.inner.lock().unwrap();
        if expected_size > self.max_bytes {
            return Err(Problem::limit(
                "download expected_size exceeds release cache disk cap",
            ));
        }
        self.ensure_dirs()?;
        let part = self.part_file(sha256);
        let _ = fs::remove_file(&part);
        let file = OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(true)
            .mode(0o600)
            .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW)
            .open(&part)
            .map_err(|e| Problem::io(format!("create download part file: {e}")))?;
        file.set_permissions(fs::Permissions::from_mode(0o600))
            .map_err(|e| Problem::io(format!("chmod download part file: {e}")))?;
        inner.downloads.insert(
            sha256.to_string(),
            DownloadSession {
                expected_size,
                part_path: part,
                intervals: Vec::new(),
            },
        );
        Ok(())
    }

    pub fn write_chunk(&self, sha256: &str, offset: u64, data: &[u8]) -> Result<(), Problem> {
        if !is_lower_hex(sha256, 64) {
            return Err(Problem::invalid("invalid download sha256"));
        }
        if data.len() > MAX_RELEASE_CHUNK_BYTES {
            return Err(Problem::limit("write_chunk exceeds 256 KiB chunk limit"));
        }
        let mut inner = self.inner.lock().unwrap();
        let sess = inner
            .downloads
            .get_mut(sha256)
            .ok_or_else(|| Problem::missing(format!("no active download for sha256: {sha256}")))?;
        if offset > sess.expected_size || (data.len() as u64) > (sess.expected_size - offset) {
            return Err(Problem::invalid(
                "write_chunk offset/length exceeds expected_size",
            ));
        }
        if data.is_empty() {
            return Ok(());
        }
        let file = OpenOptions::new()
            .write(true)
            .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW)
            .open(&sess.part_path)
            .map_err(|e| Problem::io(format!("open download part file: {e}")))?;
        let mut written = 0usize;
        while written < data.len() {
            let n = file
                .write_at(&data[written..], offset + written as u64)
                .map_err(|e| Problem::io(format!("pwrite download part file: {e}")))?;
            if n == 0 {
                return Err(Problem::io("short pwrite on download part file"));
            }
            written += n;
        }
        sess.add_interval(offset, offset + data.len() as u64);
        Ok(())
    }

    pub fn abort_download(&self, sha256: &str) {
        let mut inner = self.inner.lock().unwrap();
        if let Some(sess) = inner.downloads.remove(sha256) {
            let _ = fs::remove_file(&sess.part_path);
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub fn finalize_download(
        &self,
        sha256: &str,
        expected_size: u64,
        manifest_json: &str,
        trusted_keys: &TrustedReleaseKeys,
        host_caps: &HostReleaseCaps,
        now_ms: u64,
        trust_store: Option<&ReleaseTrustStore>,
        allow_same_seq: bool,
        defer_publication: bool,
    ) -> Result<ReleaseManifest, Problem> {
        if !is_lower_hex(sha256, 64) {
            return Err(Problem::invalid("invalid download sha256"));
        }
        let mut inner = self.inner.lock().unwrap();
        let sess = inner
            .downloads
            .remove(sha256)
            .ok_or_else(|| Problem::missing(format!("no active download for sha256: {sha256}")))?;

        let active_sha = inner.active_sha256.clone();
        let res = (|| -> Result<ReleaseManifest, Problem> {
            if sess.expected_size != expected_size {
                return Err(Problem::invalid("finalize_download expected_size mismatch"));
            }
            if !sess.is_complete() {
                return Err(Problem::invalid(
                    "download is truncated or missing byte ranges",
                ));
            }
            let vr = match trust_store {
                Some(ts) => ts.verify_manifest(
                    manifest_json,
                    trusted_keys,
                    host_caps,
                    now_ms,
                    allow_same_seq,
                ),
                None => verify_manifest_stateless(manifest_json, trusted_keys, host_caps, now_ms),
            };
            if !vr.ok {
                return Err(Problem::invalid(format!(
                    "release manifest verification failed: {}",
                    vr.error
                )));
            }
            let manifest = vr.manifest.unwrap();
            if manifest.sha256 != sha256 || manifest.size != expected_size {
                return Err(Problem::invalid(
                    "manifest sha256/size does not match downloaded binary",
                ));
            }

            let mut part_file = OpenOptions::new()
                .read(true)
                .write(true)
                .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW)
                .open(&sess.part_path)
                .map_err(|e| Problem::io(format!("open part file for verification: {e}")))?;
            let digest = hash_file_obj(
                &mut part_file,
                &sess.part_path.to_string_lossy(),
                MAX_RELEASE_BINARY_BYTES,
            )?;
            if digest.size != expected_size || digest.sha256_hex != sha256 {
                return Err(Problem::invalid(
                    "downloaded binary SHA-256 or size mismatch",
                ));
            }

            let canonical = format!("{}\n", canonical_signed_manifest_json(&manifest));
            self.evict_for_space(
                &active_sha,
                manifest.size + canonical.len() as u64,
                &manifest.sha256,
            )?;
            part_file
                .set_permissions(fs::Permissions::from_mode(0o755))
                .map_err(|e| Problem::io(format!("chmod downloaded binary 0755: {e}")))?;
            part_file
                .sync_all()
                .map_err(|e| Problem::io(format!("fsync downloaded binary: {e}")))?;
            drop(part_file);

            let stage_dir = self.cache_dir().join(format!(
                ".stage-{}-{}",
                &manifest.sha256[..12],
                random_hex(6)
            ));
            fs::create_dir_all(&stage_dir)
                .map_err(|e| Problem::io(format!("create staging dir: {e}")))?;

            let promo = (|| -> Result<(), Problem> {
                fs::rename(&sess.part_path, stage_dir.join("side2d.bin"))
                    .map_err(|e| Problem::io(format!("move verified part into staging dir: {e}")))?;
                if defer_publication {
                    write_file_atomic_mode(&stage_dir.join(".pending"), b"", 0o600)?;
                }
                write_file_atomic_mode(&stage_dir.join("manifest.json"), canonical.as_bytes(), 0o644)?;
                self.promote_staged_dir(&stage_dir, &self.entry_dir(&manifest.sha256))
            })();
            if let Err(e) = promo {
                let _ = fs::remove_dir_all(&stage_dir);
                return Err(e);
            }
            Ok(manifest)
        })();

        if res.is_err() {
            let _ = fs::remove_file(&sess.part_path);
        }
        res
    }

    pub fn get(&self, sha256: &str) -> Option<CachedRelease> {
        if !is_lower_hex(sha256, 64) {
            return None;
        }
        let _lock = self.inner.lock().unwrap();
        self.inspect_entry(&self.entry_dir(sha256), sha256)
            .map(|m| m.entry)
    }

    pub fn list(&self) -> Vec<CachedRelease> {
        let _lock = self.inner.lock().unwrap();
        let mut out: Vec<CachedRelease> = self
            .scan_entries()
            .into_iter()
            .map(|m| m.entry)
            .collect();
        out.sort_by(|a, b| {
            b.manifest
                .release_seq
                .cmp(&a.manifest.release_seq)
                .then_with(|| a.manifest.sha256.cmp(&b.manifest.sha256))
        });
        out
    }

    pub fn latest_for(
        &self,
        channel: &str,
        target_os: &str,
        target_arch: &str,
        trust_store: Option<&ReleaseTrustStore>,
    ) -> Option<CachedRelease> {
        let _lock = self.inner.lock().unwrap();
        let mut best: Option<CachedRelease> = None;
        for meta in self.scan_entries() {
            let m = &meta.entry.manifest;
            if m.channel != channel || m.target_os != target_os || m.target_arch != target_arch {
                continue;
            }
            if !self.available_locked(&m.sha256)
                || trust_store
                    .map(|ts| ts.is_quarantined(&m.sha256))
                    .unwrap_or(false)
            {
                continue;
            }
            let better = best
                .as_ref()
                .map(|b| m.release_seq > b.manifest.release_seq)
                .unwrap_or(true);
            if better {
                best = Some(meta.entry);
            }
        }
        best
    }
}
