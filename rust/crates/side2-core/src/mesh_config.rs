//! Signed data-only mesh configuration sync (`daemon/mesh_config.{hpp,cpp}`).
//!
//! Distributes schema-validated declarative config bundles (`ui_defaults`,
//! `keybinds`, `harness_metadata`) with Ed25519 signatures, monotonic
//! revisions, parent-digest conflict detection, atomic 0600 persistence,
//! last-good rollback, and local overrides that always win.

use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::io::{self, Read};
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::sync::Mutex;

use serde_json::{json, Map, Value};
use side2_crypto::{
    constant_time_equal, hex_decode, hex_encode, sha256_hex, short_fingerprint,
    spki_fingerprint_from_pubkey_pem, HostIdentity,
};
use side2_proto::{ErrorCode, Problem};

use crate::fs_util::{private_directory, write_file_atomic_mode};
use crate::strict_json::{canonical_json_string, parse_json_strict};

pub const MESH_CONFIG_SCHEMA_VERSION: u32 = 1;
pub const MAX_CONFIG_BUNDLE_BYTES: usize = 256 * 1024;
pub const MAX_CONFIG_JSON_DEPTH: usize = 12;
pub const CONFIG_BUNDLE_SIGN_DOMAIN: &str = "config-bundle-v1";

pub const CONFIG_NS_UI_DEFAULTS: &str = "ui_defaults";
pub const CONFIG_NS_KEYBINDS: &str = "keybinds";
pub const CONFIG_NS_HARNESS_METADATA: &str = "harness_metadata";

pub const ALLOWED_CONFIG_NAMESPACES: [&str; 3] = [
    CONFIG_NS_UI_DEFAULTS,
    CONFIG_NS_KEYBINDS,
    CONFIG_NS_HARNESS_METADATA,
];

pub fn is_allowed_config_namespace(ns: &str) -> bool {
    ALLOWED_CONFIG_NAMESPACES.contains(&ns)
}

#[derive(Debug, Clone)]
pub struct ConfigValidationResult {
    pub ok: bool,
    pub reason: String,
}

#[derive(Debug, Clone, PartialEq)]
pub struct MeshConfigBundle {
    pub schema_version: u32,
    pub ns: String,
    pub revision: u64,
    pub parent_sha256: String,
    pub issued_at_ms: u64,
    pub expires_at_ms: u64,
    pub key_id: String,
    pub publisher: String,
    pub data: Value,
    pub sha256: String,
    pub ed25519_sig: String,
}

impl Default for MeshConfigBundle {
    fn default() -> Self {
        Self {
            schema_version: MESH_CONFIG_SCHEMA_VERSION,
            ns: String::new(),
            revision: 0,
            parent_sha256: String::new(),
            issued_at_ms: 0,
            expires_at_ms: 0,
            key_id: String::new(),
            publisher: String::new(),
            data: Value::Object(Map::new()),
            sha256: String::new(),
            ed25519_sig: String::new(),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConfigApplyStatus {
    Applied,
    SyncDisabled,
    InvalidFormat,
    SchemaRejected,
    Expired,
    UntrustedKey,
    InvalidSignature,
    StaleRevision,
    Conflict,
    IoError,
}

pub fn config_apply_status_name(status: ConfigApplyStatus) -> &'static str {
    match status {
        ConfigApplyStatus::Applied => "applied",
        ConfigApplyStatus::SyncDisabled => "sync_disabled",
        ConfigApplyStatus::InvalidFormat => "invalid_format",
        ConfigApplyStatus::SchemaRejected => "schema_rejected",
        ConfigApplyStatus::Expired => "expired",
        ConfigApplyStatus::UntrustedKey => "untrusted_key",
        ConfigApplyStatus::InvalidSignature => "invalid_signature",
        ConfigApplyStatus::StaleRevision => "stale_revision",
        ConfigApplyStatus::Conflict => "conflict",
        ConfigApplyStatus::IoError => "io_error",
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ConfigConflict {
    pub ns: String,
    pub current_revision: u64,
    pub current_sha256: String,
    pub incoming_revision: u64,
    pub incoming_sha256: String,
    pub incoming_parent_sha256: String,
    pub incoming_publisher: String,
    pub incoming_key_id: String,
    pub diff_keys: Vec<String>,
}

#[derive(Debug, Clone)]
pub struct ConfigApplyResult {
    pub status: ConfigApplyStatus,
    pub message: String,
    pub applied: Option<MeshConfigBundle>,
    pub conflict: Option<ConfigConflict>,
}

impl ConfigApplyResult {
    pub fn ok(&self) -> bool {
        self.status == ConfigApplyStatus::Applied
    }
}

#[derive(Debug, Clone)]
pub struct EffectiveConfig {
    pub ns: String,
    pub data: Value,
    pub origins: BTreeMap<String, String>,
}

fn is_lower_hex_of_len(s: &str, expected: usize) -> bool {
    s.len() == expected && s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

fn is_safe_identifier(s: &str, max_len: usize) -> bool {
    !s.is_empty() && s.len() <= max_len && s.bytes().all(|b| b >= 0x20 && b != 0x7f)
}

fn tokenize_key(key: &str) -> Vec<String> {
    let bytes = key.as_bytes();
    let mut tokens = Vec::new();
    let mut cur = String::new();
    for i in 0..bytes.len() {
        let c = bytes[i];
        if !c.is_ascii_alphanumeric() {
            if !cur.is_empty() {
                tokens.push(std::mem::take(&mut cur));
            }
            continue;
        }
        if c.is_ascii_uppercase() && !cur.is_empty() {
            let prev = bytes[i - 1];
            if prev.is_ascii_lowercase()
                || prev.is_ascii_digit()
                || (prev.is_ascii_uppercase()
                    && i + 1 < bytes.len()
                    && bytes[i + 1].is_ascii_lowercase())
            {
                tokens.push(std::mem::take(&mut cur));
            }
        }
        cur.push(c.to_ascii_lowercase() as char);
    }
    if !cur.is_empty() {
        tokens.push(cur);
    }
    tokens
}

fn has_token(tokens: &[String], needle: &str) -> bool {
    tokens.iter().any(|t| t == needle)
}

fn contains_lua_function_syntax(lower: &str) -> bool {
    let bytes = lower.as_bytes();
    let needle = b"function";
    let mut pos = 0usize;
    while let Some(rel) = lower[pos..].find("function") {
        let idx = pos + rel;
        let left_ok = idx == 0 || !bytes[idx - 1].is_ascii_alphanumeric();
        if left_ok {
            let mut i = idx + needle.len();
            while i < bytes.len() && bytes[i].is_ascii_whitespace() {
                i += 1;
            }
            if i < bytes.len() && bytes[i] == b'(' {
                return true;
            }
            if i < bytes.len() && (bytes[i].is_ascii_alphabetic() || bytes[i] == b'_') {
                while i < bytes.len()
                    && (bytes[i].is_ascii_alphanumeric()
                        || matches!(bytes[i], b'_' | b'.' | b':'))
                {
                    i += 1;
                }
                while i < bytes.len() && bytes[i].is_ascii_whitespace() {
                    i += 1;
                }
                if i < bytes.len() && bytes[i] == b'(' {
                    return true;
                }
            }
        }
        pos = idx + needle.len();
    }
    false
}

fn contains_lua_extension(lower: &str) -> bool {
    let bytes = lower.as_bytes();
    let mut pos = 0usize;
    while let Some(rel) = lower[pos..].find(".lua") {
        let after = pos + rel + 4;
        if after == bytes.len() || !bytes[after].is_ascii_alphanumeric() {
            return true;
        }
        pos = after;
    }
    false
}

fn check_denied_key(key: &str, ns: &str) -> Option<String> {
    if key.is_empty() || key.len() > 256 {
        return Some("config key must be 1..256 bytes".into());
    }
    if key.bytes().any(|b| b < 0x20 || b == 0x7f) {
        return Some("config key contains control or NUL byte".into());
    }
    let lower = key.to_ascii_lowercase();
    const DENIED_SUBSTRS: &[&str] = &[
        "host.key",
        "host.pub",
        "host.crt",
        "release.key",
        "phone_token",
        "known_peers",
        "trusted_release_keys",
        "trusted_config_keys",
        "auto_update",
        "auto_close_exited",
        "dead_orphan_ttl",
        "dead_kept_ttl",
        "init.lua",
        "fleet.lua",
        "hosts.lua",
        "tokens.json",
        "os.execute",
        "io.popen",
        "loadstring",
        "dofile",
        "loadfile",
    ];
    for pat in DENIED_SUBSTRS {
        if lower.contains(pat) {
            return Some(format!("denylisted config key matches '{pat}'"));
        }
    }
    if contains_lua_extension(&lower) {
        return Some(format!("denylisted .lua config key '{key}'"));
    }

    let tokens = tokenize_key(key);
    const DENIED_TOKENS: &[&str] = &[
        "token",
        "tokens",
        "secret",
        "secrets",
        "password",
        "passwd",
        "credential",
        "credentials",
        "privkey",
        "reap",
        "reaper",
        "reaping",
        "hook",
        "hooks",
        "command",
        "commands",
        "cmd",
        "exec",
        "execute",
        "executable",
        "shell",
        "script",
        "scripts",
        "lua",
        "spawn",
        "argv",
        "updater",
        "autoupdate",
        "knownpeers",
        "truststore",
    ];
    for tok in DENIED_TOKENS {
        if has_token(&tokens, tok) {
            return Some(format!("denylisted config key token '{tok}' in '{key}'"));
        }
    }

    if has_token(&tokens, "auto") && has_token(&tokens, "update") {
        return Some(format!("denylisted update policy key '{key}'"));
    }
    if has_token(&tokens, "update") && has_token(&tokens, "policy") {
        return Some(format!("denylisted update policy key '{key}'"));
    }
    if has_token(&tokens, "host") && has_token(&tokens, "key") {
        return Some(format!("denylisted host key pattern '{key}'"));
    }
    if has_token(&tokens, "release") && (has_token(&tokens, "key") || has_token(&tokens, "keys")) {
        return Some(format!("denylisted release key pattern '{key}'"));
    }
    if has_token(&tokens, "private") && has_token(&tokens, "key") {
        return Some(format!("denylisted private key pattern '{key}'"));
    }
    if has_token(&tokens, "signing") && has_token(&tokens, "key") {
        return Some(format!("denylisted signing key pattern '{key}'"));
    }
    if has_token(&tokens, "trusted") && (has_token(&tokens, "key") || has_token(&tokens, "keys")) {
        return Some(format!("denylisted trusted key pattern '{key}'"));
    }
    if has_token(&tokens, "dead") && has_token(&tokens, "ttl") {
        return Some(format!("denylisted reap TTL key '{key}'"));
    }

    if ns == CONFIG_NS_HARNESS_METADATA {
        const DENIED_HARNESS: &[&str] = &[
            "bin",
            "binary",
            "program",
            "path",
            "filepath",
            "args",
            "template",
            "launch",
            "run",
            "wrapper",
            "entrypoint",
            "env",
            "cwd",
            "workdir",
        ];
        for tok in DENIED_HARNESS {
            if has_token(&tokens, tok) {
                return Some(format!(
                    "harness_metadata forbids executable/command key '{key}'"
                ));
            }
        }
    }
    None
}

fn check_denied_string_value(val: &str, ns: &str) -> Option<String> {
    if val.as_bytes().contains(&0) {
        return Some("string value contains NUL byte".into());
    }
    let lower = val.to_ascii_lowercase();
    if contains_lua_extension(&lower) {
        return Some("string value references .lua file".into());
    }
    if contains_lua_function_syntax(&lower) {
        return Some("string value contains executable Lua function snippet".into());
    }
    const DENIED_VALS: &[&str] = &[
        "os.execute",
        "io.popen",
        "loadstring",
        "dofile",
        "loadfile",
        "package.loadlib",
        "debug.sethook",
        "debug.getinfo",
        "setfenv",
        "getfenv",
        "-----begin ",
        "private key",
        "host.key",
        "release.key",
        "tokens.json",
        "known_peers.json",
        "trusted_release_keys",
        "trusted_config_keys",
        "phone_token",
    ];
    for pat in DENIED_VALS {
        if lower.contains(pat) {
            return Some(format!("string value matches forbidden pattern '{pat}'"));
        }
    }
    if ns == CONFIG_NS_HARNESS_METADATA {
        let trimmed = val.trim();
        if trimmed.starts_with('/')
            || trimmed.starts_with("~/")
            || trimmed.starts_with("./")
            || trimmed.starts_with("../")
            || trimmed.starts_with("#!/")
        {
            return Some("harness_metadata forbids executable/filesystem path value".into());
        }
        for meta in ["$(", "${", "`", "&&", "||", ";", "|", "\n", "\r"] {
            if val.contains(meta) {
                return Some("harness_metadata forbids shell/command syntax in value".into());
            }
        }
    }
    None
}

fn validate_node_recursive(node: &Value, ns: &str, depth: usize) -> ConfigValidationResult {
    match node {
        Value::Object(map) => {
            if depth > MAX_CONFIG_JSON_DEPTH {
                return ConfigValidationResult {
                    ok: false,
                    reason: format!("JSON nesting depth exceeds maximum ({MAX_CONFIG_JSON_DEPTH})"),
                };
            }
            for (k, v) in map {
                if let Some(err) = check_denied_key(k, ns) {
                    return ConfigValidationResult {
                        ok: false,
                        reason: err,
                    };
                }
                if ns == CONFIG_NS_KEYBINDS && depth == 1 {
                    match v {
                        Value::String(s) if !s.is_empty() => {}
                        Value::String(_) => {
                            return ConfigValidationResult {
                                ok: false,
                                reason: "keybinds action string must not be empty".into(),
                            };
                        }
                        Value::Array(arr) if !arr.is_empty() => {
                            for el in arr {
                                match el {
                                    Value::String(s) if !s.is_empty() => {}
                                    Value::String(_) => {
                                        return ConfigValidationResult {
                                            ok: false,
                                            reason:
                                                "keybinds action array element must not be empty"
                                                    .into(),
                                        };
                                    }
                                    _ => {
                                        return ConfigValidationResult {
                                            ok: false,
                                            reason:
                                                "keybinds values must be strings or flat arrays of strings"
                                                    .into(),
                                        };
                                    }
                                }
                            }
                        }
                        Value::Array(_) => {
                            return ConfigValidationResult {
                                ok: false,
                                reason: "keybinds action array must not be empty".into(),
                            };
                        }
                        _ => {
                            return ConfigValidationResult {
                                ok: false,
                                reason:
                                    "keybinds values must be strings or flat arrays of strings"
                                        .into(),
                            };
                        }
                    }
                }
                let next_depth = if v.is_object() || v.is_array() {
                    depth + 1
                } else {
                    depth
                };
                let sub = validate_node_recursive(v, ns, next_depth);
                if !sub.ok {
                    return sub;
                }
            }
            ConfigValidationResult {
                ok: true,
                reason: String::new(),
            }
        }
        Value::Array(arr) => {
            if depth > MAX_CONFIG_JSON_DEPTH {
                return ConfigValidationResult {
                    ok: false,
                    reason: format!("JSON nesting depth exceeds maximum ({MAX_CONFIG_JSON_DEPTH})"),
                };
            }
            for el in arr {
                let next_depth = if el.is_object() || el.is_array() {
                    depth + 1
                } else {
                    depth
                };
                let sub = validate_node_recursive(el, ns, next_depth);
                if !sub.ok {
                    return sub;
                }
            }
            ConfigValidationResult {
                ok: true,
                reason: String::new(),
            }
        }
        Value::String(s) => {
            if let Some(err) = check_denied_string_value(s, ns) {
                return ConfigValidationResult {
                    ok: false,
                    reason: err,
                };
            }
            ConfigValidationResult {
                ok: true,
                reason: String::new(),
            }
        }
        Value::Number(n) => {
            if let Some(f) = n.as_f64() {
                if !f.is_finite() {
                    return ConfigValidationResult {
                        ok: false,
                        reason: "non-finite floating-point value in config".into(),
                    };
                }
            }
            ConfigValidationResult {
                ok: true,
                reason: String::new(),
            }
        }
        Value::Bool(_) | Value::Null => ConfigValidationResult {
            ok: true,
            reason: String::new(),
        },
    }
}

pub fn validate_config_bundle_data(ns: &str, data: &Value) -> ConfigValidationResult {
    if !is_allowed_config_namespace(ns) {
        return ConfigValidationResult {
            ok: false,
            reason: format!("unknown config namespace '{ns}'"),
        };
    }
    if !data.is_object() {
        return ConfigValidationResult {
            ok: false,
            reason: "config bundle data must be a JSON object".into(),
        };
    }
    let serialized = canonical_json_string(data);
    if serialized.len() > MAX_CONFIG_BUNDLE_BYTES {
        return ConfigValidationResult {
            ok: false,
            reason: format!(
                "config bundle data exceeds maximum size ({MAX_CONFIG_BUNDLE_BYTES} bytes)"
            ),
        };
    }
    validate_node_recursive(data, ns, 1)
}

pub fn canonical_unsigned_bundle_json(bundle: &MeshConfigBundle) -> String {
    let v = json!({
        "schema_version": bundle.schema_version,
        "ns": bundle.ns,
        "revision": bundle.revision,
        "parent_sha256": bundle.parent_sha256,
        "issued_at_ms": bundle.issued_at_ms,
        "expires_at_ms": bundle.expires_at_ms,
        "key_id": bundle.key_id,
        "publisher": bundle.publisher,
        "data": bundle.data,
    });
    canonical_json_string(&v)
}

pub fn bundle_to_json(bundle: &MeshConfigBundle) -> Value {
    json!({
        "schema_version": bundle.schema_version,
        "ns": bundle.ns,
        "revision": bundle.revision,
        "parent_sha256": bundle.parent_sha256,
        "issued_at_ms": bundle.issued_at_ms,
        "expires_at_ms": bundle.expires_at_ms,
        "key_id": bundle.key_id,
        "publisher": bundle.publisher,
        "data": bundle.data,
        "sha256": bundle.sha256,
        "ed25519_sig": bundle.ed25519_sig,
    })
}

pub fn bundle_to_json_string(bundle: &MeshConfigBundle) -> String {
    canonical_json_string(&bundle_to_json(bundle))
}

pub fn sign_config_bundle(
    bundle: &mut MeshConfigBundle,
    priv_key_pem: &str,
    key_id: &str,
) -> Result<(), Problem> {
    if bundle.schema_version != MESH_CONFIG_SCHEMA_VERSION {
        return Err(Problem::invalid("unsupported config schema_version"));
    }
    if !is_safe_identifier(key_id, 128) {
        return Err(Problem::invalid("invalid signing key_id"));
    }
    if !is_safe_identifier(&bundle.publisher, 128) {
        return Err(Problem::invalid("invalid bundle publisher"));
    }
    if bundle.revision == 0 {
        return Err(Problem::invalid("bundle revision must be >= 1"));
    }
    if bundle.revision == 1 && !bundle.parent_sha256.is_empty() {
        return Err(Problem::invalid(
            "revision 1 bundle must have empty parent_sha256",
        ));
    }
    if bundle.revision > 1 && !is_lower_hex_of_len(&bundle.parent_sha256, 64) {
        return Err(Problem::invalid(
            "revision > 1 bundle must have 64-char hex parent_sha256",
        ));
    }
    if bundle.issued_at_ms == 0 || bundle.expires_at_ms <= bundle.issued_at_ms {
        return Err(Problem::invalid(
            "bundle expires_at_ms must exceed issued_at_ms (> 0)",
        ));
    }
    let valid = validate_config_bundle_data(&bundle.ns, &bundle.data);
    if !valid.ok {
        return Err(Problem::invalid(format!(
            "bundle data failed validation: {}",
            valid.reason
        )));
    }

    bundle.key_id = key_id.to_string();
    let canonical = canonical_unsigned_bundle_json(bundle);
    if canonical.len() > MAX_CONFIG_BUNDLE_BYTES {
        return Err(Problem::limit(
            "canonical unsigned bundle exceeds 256 KiB limit",
        ));
    }
    bundle.sha256 = sha256_hex(canonical.as_bytes());
    let signer = HostIdentity {
        state_dir: PathBuf::new(),
        host_label: String::new(),
        private_key_pem: priv_key_pem.to_string(),
        public_key_pem: String::new(),
        cert_pem: String::new(),
        fingerprint_hex: String::new(),
    };
    let sig = signer.ed25519_sign(CONFIG_BUNDLE_SIGN_DOMAIN, canonical.as_bytes())?;
    bundle.ed25519_sig = hex_encode(&sig);

    if bundle_to_json_string(bundle).len() > MAX_CONFIG_BUNDLE_BYTES {
        return Err(Problem::limit("signed config bundle exceeds 256 KiB limit"));
    }
    Ok(())
}

fn normalize_pubkey_pem(raw: &str) -> Result<String, Problem> {
    let mut s = raw.trim().to_string();
    if s.is_empty() {
        return Err(Problem::invalid("empty public key"));
    }
    if !s.contains("-----BEGIN ") {
        let mut pem = String::from("-----BEGIN PUBLIC KEY-----\n");
        let bytes = s.as_bytes();
        for chunk in bytes.chunks(64) {
            pem.push_str(std::str::from_utf8(chunk).unwrap_or(""));
            pem.push('\n');
        }
        pem.push_str("-----END PUBLIC KEY-----\n");
        s = pem;
    } else if !s.ends_with('\n') {
        s.push('\n');
    }
    let _ = spki_fingerprint_from_pubkey_pem(&s)?;
    Ok(s)
}

fn unescape_inline_newlines(raw: &str) -> String {
    raw.replace("\\n", "\n")
}

pub fn parse_trusted_config_keys(content: &str) -> Result<BTreeMap<String, String>, Problem> {
    let mut keys: BTreeMap<String, String> = BTreeMap::new();
    let trimmed = content.trim();
    if trimmed.is_empty() {
        return Ok(keys);
    }

    let mut insert_key = |kid: &str, pem_raw: &str| -> Result<(), Problem> {
        if !is_safe_identifier(kid, 128) {
            return Err(Problem::invalid(format!("invalid trusted key_id '{kid}'")));
        }
        let pem = normalize_pubkey_pem(pem_raw)?;
        if keys.contains_key(kid) {
            return Err(Problem::invalid(format!("duplicate trusted key_id '{kid}'")));
        }
        keys.insert(kid.to_string(), pem);
        Ok(())
    };

    if trimmed.starts_with('{') || trimmed.starts_with('[') {
        let parsed = parse_json_strict(trimmed, MAX_CONFIG_BUNDLE_BYTES, 4);
        if !parsed.ok {
            return Err(Problem::invalid(format!(
                "invalid trusted keys JSON: {}",
                parsed.error
            )));
        }
        let parse_array = |arr: &[Value], insert: &mut dyn FnMut(&str, &str) -> Result<(), Problem>| -> Result<(), Problem> {
            for entry in arr {
                let obj = entry.as_object().ok_or_else(|| {
                    Problem::invalid(
                        "trusted keys JSON array entry requires string key_id and pubkey_pem",
                    )
                })?;
                let kid = obj
                    .get("key_id")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| {
                        Problem::invalid(
                            "trusted keys JSON array entry requires string key_id and pubkey_pem",
                        )
                    })?;
                let pem = obj
                    .get("pubkey_pem")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| {
                        Problem::invalid(
                            "trusted keys JSON array entry requires string key_id and pubkey_pem",
                        )
                    })?;
                insert(kid, pem)?;
            }
            Ok(())
        };

        if let Some(arr) = parsed.value.as_array() {
            parse_array(arr, &mut insert_key)?;
            return Ok(keys);
        }
        let obj = parsed
            .value
            .as_object()
            .ok_or_else(|| Problem::invalid("trusted keys JSON must be object or array"))?;
        if let Some(knode) = obj.get("keys") {
            if let Some(map) = knode.as_object() {
                for (kid, val) in map {
                    let s = val.as_str().ok_or_else(|| {
                        Problem::invalid(format!("trusted key value for '{kid}' must be string"))
                    })?;
                    insert_key(kid, s)?;
                }
                return Ok(keys);
            }
            if let Some(arr) = knode.as_array() {
                parse_array(arr, &mut insert_key)?;
                return Ok(keys);
            }
            return Err(Problem::invalid(
                "trusted keys JSON 'keys' field must be object or array",
            ));
        }
        for (kid, val) in obj {
            let s = val.as_str().ok_or_else(|| {
                Problem::invalid(format!("trusted key value for '{kid}' must be string"))
            })?;
            insert_key(kid, s)?;
        }
        return Ok(keys);
    }

    // Line / tagged-PEM format.
    let mut pending_key_id = String::new();
    let mut in_pem = false;
    let mut pem_buf = String::new();

    for raw_line in trimmed.lines() {
        let line = raw_line.trim_end_matches('\r');
        let t = line.trim();

        if in_pem {
            pem_buf.push_str(line);
            pem_buf.push('\n');
            if t == "-----END PUBLIC KEY-----" {
                let pem = normalize_pubkey_pem(&pem_buf)?;
                let kid = if pending_key_id.is_empty() {
                    short_fingerprint(&spki_fingerprint_from_pubkey_pem(&pem)?).to_string()
                } else {
                    std::mem::take(&mut pending_key_id)
                };
                insert_key(&kid, &pem)?;
                pem_buf.clear();
                in_pem = false;
            }
            continue;
        }

        if t.is_empty() {
            continue;
        }

        let dir = t.strip_prefix('#').map(|s| s.trim()).unwrap_or(t);
        if dir.starts_with('[') && dir.ends_with(']') && dir.len() >= 2 {
            let id = dir[1..dir.len() - 1].trim();
            if !id.is_empty() {
                pending_key_id = id.to_string();
                continue;
            }
        }
        let lower_dir = dir.to_ascii_lowercase();
        if lower_dir.starts_with("key_id:") || lower_dir.starts_with("key_id=") {
            let id = dir[7..].trim();
            if !id.is_empty() {
                pending_key_id = id.to_string();
                continue;
            }
        }

        if t.starts_with('#') {
            continue;
        }
        if t == "-----BEGIN PUBLIC KEY-----" {
            in_pem = true;
            pem_buf = "-----BEGIN PUBLIC KEY-----\n".to_string();
            continue;
        }

        let Some(sep) = t.find([' ', '\t', '=']) else {
            return Err(Problem::invalid(format!(
                "malformed trusted_config_keys line: '{t}'"
            )));
        };
        let kid = t[..sep].trim();
        let val = t[sep + 1..].trim();
        if val.is_empty() {
            return Err(Problem::invalid(format!(
                "missing key material for key_id '{kid}'"
            )));
        }
        let unescaped = unescape_inline_newlines(val);
        insert_key(kid, &unescaped)?;
        pending_key_id.clear();
    }

    if in_pem {
        return Err(Problem::invalid(
            "unterminated PEM block in trusted config keys",
        ));
    }
    Ok(keys)
}

fn read_regular_file_bounded(path: &Path, max_bytes: usize) -> Result<Option<String>, Problem> {
    let mut file = match fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW)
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

fn collect_diff_keys(a: &Value, b: &Value, prefix: &str, out: &mut Vec<String>) {
    if a == b {
        return;
    }
    if let (Some(ma), Some(mb)) = (a.as_object(), b.as_object()) {
        let mut keys: BTreeSet<&String> = BTreeSet::new();
        for k in ma.keys() {
            keys.insert(k);
        }
        for k in mb.keys() {
            keys.insert(k);
        }
        for k in keys {
            let path = if prefix.is_empty() {
                k.clone()
            } else {
                format!("{prefix}.{k}")
            };
            match (ma.get(k), mb.get(k)) {
                (Some(va), Some(vb)) => collect_diff_keys(va, vb, &path, out),
                _ => out.push(path),
            }
        }
        return;
    }
    if !prefix.is_empty() {
        out.push(prefix.to_string());
    }
}

fn extract_u64_strict(obj: &Map<String, Value>, field: &str) -> Result<u64, String> {
    let v = obj
        .get(field)
        .ok_or_else(|| format!("missing required field '{field}'"))?;
    if let Some(u) = v.as_u64() {
        return Ok(u);
    }
    if let Some(i) = v.as_i64() {
        if i >= 0 {
            return Ok(i as u64);
        }
    }
    Err(format!("field '{field}' must be a non-negative integer"))
}

fn extract_str_strict(obj: &Map<String, Value>, field: &str) -> Result<String, String> {
    obj.get(field)
        .and_then(|v| v.as_str())
        .map(String::from)
        .ok_or_else(|| format!("field '{field}' must be a string"))
}

fn extract_bundle_from_json(
    root: &Value,
) -> Result<MeshConfigBundle, (ConfigApplyStatus, String)> {
    let obj = root
        .as_object()
        .ok_or_else(|| (ConfigApplyStatus::InvalidFormat, "config bundle root must be a JSON object".into()))?;
    const ALLOWED: &[&str] = &[
        "schema_version",
        "ns",
        "revision",
        "parent_sha256",
        "issued_at_ms",
        "expires_at_ms",
        "key_id",
        "publisher",
        "data",
        "sha256",
        "ed25519_sig",
    ];
    for k in obj.keys() {
        if !ALLOWED.contains(&k.as_str()) {
            return Err((
                ConfigApplyStatus::InvalidFormat,
                format!("unexpected bundle envelope field '{k}'"),
            ));
        }
    }

    let schema_ver = extract_u64_strict(obj, "schema_version")
        .map_err(|e| (ConfigApplyStatus::InvalidFormat, e))?;
    if schema_ver != MESH_CONFIG_SCHEMA_VERSION as u64 {
        return Err((
            ConfigApplyStatus::InvalidFormat,
            format!("unsupported schema_version: {schema_ver}"),
        ));
    }
    let ns = extract_str_strict(obj, "ns").map_err(|e| (ConfigApplyStatus::InvalidFormat, e))?;
    if !is_allowed_config_namespace(&ns) {
        return Err((
            ConfigApplyStatus::SchemaRejected,
            format!("unknown config namespace '{ns}'"),
        ));
    }
    let revision = extract_u64_strict(obj, "revision")
        .map_err(|e| (ConfigApplyStatus::InvalidFormat, e))?;
    if revision == 0 {
        return Err((
            ConfigApplyStatus::InvalidFormat,
            "bundle revision must be >= 1".into(),
        ));
    }
    let parent_sha256 = extract_str_strict(obj, "parent_sha256")
        .map_err(|e| (ConfigApplyStatus::InvalidFormat, e))?;
    if revision == 1 {
        if !parent_sha256.is_empty() {
            return Err((
                ConfigApplyStatus::InvalidFormat,
                "revision 1 bundle must have empty parent_sha256".into(),
            ));
        }
    } else if !is_lower_hex_of_len(&parent_sha256, 64) {
        return Err((
            ConfigApplyStatus::InvalidFormat,
            "revision > 1 bundle must have 64-char lowercase hex parent_sha256".into(),
        ));
    }

    let issued_at_ms = extract_u64_strict(obj, "issued_at_ms")
        .map_err(|e| (ConfigApplyStatus::InvalidFormat, e))?;
    let expires_at_ms = extract_u64_strict(obj, "expires_at_ms")
        .map_err(|e| (ConfigApplyStatus::InvalidFormat, e))?;
    if issued_at_ms == 0 || expires_at_ms <= issued_at_ms {
        return Err((
            ConfigApplyStatus::InvalidFormat,
            "bundle expires_at_ms must be greater than issued_at_ms (> 0)".into(),
        ));
    }

    let key_id = extract_str_strict(obj, "key_id")
        .map_err(|e| (ConfigApplyStatus::InvalidFormat, e))?;
    if !is_safe_identifier(&key_id, 128) {
        return Err((ConfigApplyStatus::InvalidFormat, "invalid bundle key_id".into()));
    }
    let publisher = extract_str_strict(obj, "publisher")
        .map_err(|e| (ConfigApplyStatus::InvalidFormat, e))?;
    if !is_safe_identifier(&publisher, 128) {
        return Err((
            ConfigApplyStatus::InvalidFormat,
            "invalid bundle publisher".into(),
        ));
    }

    let data = obj
        .get("data")
        .filter(|v| v.is_object())
        .cloned()
        .ok_or_else(|| {
            (
                ConfigApplyStatus::SchemaRejected,
                "bundle 'data' field must be a JSON object".into(),
            )
        })?;

    let sha256 = extract_str_strict(obj, "sha256")
        .map_err(|e| (ConfigApplyStatus::InvalidFormat, e))?;
    if !is_lower_hex_of_len(&sha256, 64) {
        return Err((
            ConfigApplyStatus::InvalidSignature,
            "bundle sha256 must be 64 lowercase hex characters".into(),
        ));
    }
    let ed25519_sig = extract_str_strict(obj, "ed25519_sig")
        .map_err(|e| (ConfigApplyStatus::InvalidFormat, e))?;
    if !is_lower_hex_of_len(&ed25519_sig, 128) {
        return Err((
            ConfigApplyStatus::InvalidSignature,
            "bundle ed25519_sig must be 128 lowercase hex characters".into(),
        ));
    }

    Ok(MeshConfigBundle {
        schema_version: schema_ver as u32,
        ns,
        revision,
        parent_sha256,
        issued_at_ms,
        expires_at_ms,
        key_id,
        publisher,
        data,
        sha256,
        ed25519_sig,
    })
}

fn conflict_to_json(c: &ConfigConflict) -> Value {
    json!({
        "ns": c.ns,
        "current_revision": c.current_revision,
        "current_sha256": c.current_sha256,
        "incoming_revision": c.incoming_revision,
        "incoming_sha256": c.incoming_sha256,
        "incoming_parent_sha256": c.incoming_parent_sha256,
        "incoming_publisher": c.incoming_publisher,
        "incoming_key_id": c.incoming_key_id,
        "diff_keys": c.diff_keys,
    })
}

fn conflict_from_json(v: &Value) -> Option<ConfigConflict> {
    let obj = v.as_object()?;
    let ns = obj.get("ns")?.as_str()?.to_string();
    if !is_allowed_config_namespace(&ns) {
        return None;
    }
    Some(ConfigConflict {
        ns,
        current_revision: obj.get("current_revision")?.as_u64()?,
        current_sha256: obj.get("current_sha256")?.as_str()?.to_string(),
        incoming_revision: obj.get("incoming_revision")?.as_u64()?,
        incoming_sha256: obj.get("incoming_sha256")?.as_str()?.to_string(),
        incoming_parent_sha256: obj
            .get("incoming_parent_sha256")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string(),
        incoming_publisher: obj
            .get("incoming_publisher")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string(),
        incoming_key_id: obj
            .get("incoming_key_id")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string(),
        diff_keys: obj
            .get("diff_keys")
            .and_then(|v| v.as_array())
            .map(|a| {
                a.iter()
                    .filter_map(|e| e.as_str().map(String::from))
                    .collect()
            })
            .unwrap_or_default(),
    })
}

struct StoreInner {
    trusted_keys: BTreeMap<String, String>,
    trusted_keys_source: String,
    local_overrides: BTreeMap<String, Value>,
    active: BTreeMap<String, MeshConfigBundle>,
    last_good: BTreeMap<String, MeshConfigBundle>,
    conflicts: BTreeMap<String, ConfigConflict>,
    /// Per namespace, the hashes of bundles an operator rolled back. A peer
    /// still holds them, signed and unexpired, and would otherwise put one
    /// straight back at its next sync.
    rolled_back: BTreeMap<String, Vec<String>>,
}

/// How many rolled-back bundles are remembered per namespace.
const ROLLED_BACK_MAX: usize = 16;

pub struct MeshConfigStore {
    state_dir: PathBuf,
    config_dir: PathBuf,
    inner: Mutex<StoreInner>,
}

impl MeshConfigStore {
    pub fn new(state_dir: impl AsRef<Path>, config_dir: impl AsRef<Path>) -> Self {
        Self {
            state_dir: state_dir.as_ref().to_path_buf(),
            config_dir: config_dir.as_ref().to_path_buf(),
            inner: Mutex::new(StoreInner {
                trusted_keys: BTreeMap::new(),
                trusted_keys_source: String::new(),
                local_overrides: BTreeMap::new(),
                active: BTreeMap::new(),
                last_good: BTreeMap::new(),
                conflicts: BTreeMap::new(),
                rolled_back: BTreeMap::new(),
            }),
        }
    }

    pub fn open(
        state_dir: impl AsRef<Path>,
        config_dir: impl AsRef<Path>,
    ) -> Result<Self, Problem> {
        let store = Self::new(state_dir, config_dir);
        store.load()?;
        Ok(store)
    }

    pub fn sync_enabled() -> bool {
        let Ok(v) = std::env::var("SIDE2_MESH_CONFIG_SYNC") else {
            return true;
        };
        let low = v.trim().to_ascii_lowercase();
        !matches!(low.as_str(), "0" | "false" | "off" | "no")
    }

    pub fn state_dir(&self) -> &Path {
        &self.state_dir
    }

    pub fn config_dir(&self) -> &Path {
        &self.config_dir
    }

    fn mesh_config_dir(&self) -> PathBuf {
        self.state_dir.join("mesh_config")
    }
    fn active_path(&self, ns: &str) -> PathBuf {
        self.mesh_config_dir().join(format!("{ns}.json"))
    }
    fn last_good_path(&self, ns: &str) -> PathBuf {
        self.mesh_config_dir().join(format!("{ns}.last_good.json"))
    }
    fn conflict_path(&self, ns: &str) -> PathBuf {
        self.mesh_config_dir().join(format!("{ns}.conflict.json"))
    }
    fn rolled_back_path(&self, ns: &str) -> PathBuf {
        self.mesh_config_dir().join(format!("{ns}.rolled_back.json"))
    }

    fn save_rolled_back(&self, ns: &str, hashes: &[String]) -> Result<(), Problem> {
        if hashes.is_empty() {
            let _ = fs::remove_file(self.rolled_back_path(ns));
            return Ok(());
        }
        let mut s = serde_json::to_string_pretty(&json!({ "sha256": hashes })).unwrap_or_default();
        s.push('\n');
        write_file_atomic_mode(&self.rolled_back_path(ns), s.as_bytes(), 0o600)
    }

    fn ensure_storage_dirs(&self) -> Result<(), Problem> {
        private_directory(&self.state_dir)?;
        private_directory(&self.mesh_config_dir())?;
        Ok(())
    }

    fn load_trusted_keys_locked(&self, inner: &mut StoreInner) -> Result<(), Problem> {
        inner.trusted_keys.clear();
        inner.trusted_keys_source.clear();

        if let Ok(env_cfg) = std::env::var("SIDE2_TRUSTED_CONFIG_KEYS") {
            if !env_cfg.is_empty() {
                let ep = PathBuf::from(&env_cfg);
                if let Some(raw) = read_regular_file_bounded(&ep, MAX_CONFIG_BUNDLE_BYTES)? {
                    inner.trusted_keys = parse_trusted_config_keys(&raw)?;
                    inner.trusted_keys_source = env_cfg;
                    return Ok(());
                }
            }
        }
        if !self.config_dir.as_os_str().is_empty() {
            let primary = self.config_dir.join("trusted_config_keys.pub");
            if let Some(raw) = read_regular_file_bounded(&primary, MAX_CONFIG_BUNDLE_BYTES)? {
                inner.trusted_keys = parse_trusted_config_keys(&raw)?;
                inner.trusted_keys_source = primary.to_string_lossy().into_owned();
                return Ok(());
            }
            let fallback = self.config_dir.join("trusted_release_keys.pub");
            if let Some(raw) = read_regular_file_bounded(&fallback, MAX_CONFIG_BUNDLE_BYTES)? {
                inner.trusted_keys = parse_trusted_config_keys(&raw)?;
                inner.trusted_keys_source = fallback.to_string_lossy().into_owned();
                return Ok(());
            }
        }
        if let Ok(env_rel) = std::env::var("SIDE2_TRUSTED_RELEASE_KEYS") {
            if !env_rel.is_empty() {
                let ep = PathBuf::from(&env_rel);
                if let Some(raw) = read_regular_file_bounded(&ep, MAX_CONFIG_BUNDLE_BYTES)? {
                    inner.trusted_keys = parse_trusted_config_keys(&raw)?;
                    inner.trusted_keys_source = env_rel;
                }
            }
        }
        Ok(())
    }

    fn load_local_overrides_locked(&self, inner: &mut StoreInner) -> Result<(), Problem> {
        inner.local_overrides.clear();
        if self.config_dir.as_os_str().is_empty() {
            return Ok(());
        }
        let p = self.config_dir.join("local_overrides.json");
        let Some(raw) = read_regular_file_bounded(&p, MAX_CONFIG_BUNDLE_BYTES)? else {
            return Ok(());
        };
        let parsed = parse_json_strict(&raw, MAX_CONFIG_BUNDLE_BYTES, MAX_CONFIG_JSON_DEPTH + 1);
        if !parsed.ok {
            return Err(Problem::invalid(format!(
                "failed to parse local_overrides.json: {}",
                parsed.error
            )));
        }
        let obj = parsed.value.as_object().ok_or_else(|| {
            Problem::invalid("local_overrides.json root must be a JSON object")
        })?;
        for (ns, v) in obj {
            if !is_allowed_config_namespace(ns) {
                return Err(Problem::invalid(format!(
                    "unknown namespace in local_overrides.json: '{ns}'"
                )));
            }
            if !v.is_object() {
                return Err(Problem::invalid(format!(
                    "local_overrides.json entry for '{ns}' must be a JSON object"
                )));
            }
            inner.local_overrides.insert(ns.clone(), v.clone());
        }
        Ok(())
    }

    fn load_persisted_bundle(
        &self,
        path: &Path,
        expected_ns: &str,
    ) -> Result<Option<MeshConfigBundle>, Problem> {
        let Some(raw) = read_regular_file_bounded(path, MAX_CONFIG_BUNDLE_BYTES)? else {
            return Ok(None);
        };
        let parsed = parse_json_strict(&raw, MAX_CONFIG_BUNDLE_BYTES, MAX_CONFIG_JSON_DEPTH + 1);
        if !parsed.ok {
            return Err(Problem::invalid(format!(
                "corrupt persisted bundle {}: {}",
                path.display(),
                parsed.error
            )));
        }
        let bundle = extract_bundle_from_json(&parsed.value).map_err(|(_, e)| {
            Problem::invalid(format!("invalid persisted bundle {}: {e}", path.display()))
        })?;
        if bundle.ns != expected_ns {
            return Err(Problem::invalid(format!(
                "persisted bundle namespace mismatch in {}",
                path.display()
            )));
        }
        let valid = validate_config_bundle_data(&bundle.ns, &bundle.data);
        if !valid.ok {
            return Err(Problem::invalid(format!(
                "persisted bundle failed schema validation in {}: {}",
                path.display(),
                valid.reason
            )));
        }
        let canonical = canonical_unsigned_bundle_json(&bundle);
        let computed = sha256_hex(canonical.as_bytes());
        if !constant_time_equal(computed.as_bytes(), bundle.sha256.as_bytes()) {
            return Err(Problem::invalid(format!(
                "persisted bundle sha256 mismatch in {}",
                path.display()
            )));
        }
        Ok(Some(bundle))
    }

    pub fn load(&self) -> Result<(), Problem> {
        let mut inner = self.inner.lock().unwrap();
        inner.active.clear();
        inner.last_good.clear();
        inner.conflicts.clear();
        inner.rolled_back.clear();
        self.load_trusted_keys_locked(&mut inner)?;
        self.load_local_overrides_locked(&mut inner)?;

        if self.state_dir.as_os_str().is_empty() {
            return Ok(());
        }
        for ns in ALLOWED_CONFIG_NAMESPACES {
            if let Some(b) = self.load_persisted_bundle(&self.active_path(ns), ns)? {
                inner.active.insert(ns.to_string(), b);
            }
            if let Some(lg) = self.load_persisted_bundle(&self.last_good_path(ns), ns)? {
                inner.last_good.insert(ns.to_string(), lg);
            }
            if let Some(raw_c) =
                read_regular_file_bounded(&self.conflict_path(ns), MAX_CONFIG_BUNDLE_BYTES)?
            {
                let parsed = parse_json_strict(&raw_c, MAX_CONFIG_BUNDLE_BYTES, 4);
                if parsed.ok {
                    if let Some(c) = conflict_from_json(&parsed.value) {
                        inner.conflicts.insert(ns.to_string(), c);
                    }
                }
            }
            if let Some(raw) =
                read_regular_file_bounded(&self.rolled_back_path(ns), MAX_CONFIG_BUNDLE_BYTES)?
            {
                // A list that cannot be read must not be taken for an empty
                // one: that would let a rolled-back bundle return.
                let parsed = parse_json_strict(&raw, MAX_CONFIG_BUNDLE_BYTES, 4);
                let hashes = parsed
                    .value
                    .get("sha256")
                    .and_then(|v| v.as_array())
                    .filter(|_| parsed.ok)
                    .ok_or_else(|| {
                        Problem::invalid(format!("corrupt {ns}.rolled_back.json"))
                    })?;
                let hashes: Vec<String> = hashes
                    .iter()
                    .filter_map(|v| v.as_str().map(String::from))
                    .collect();
                inner.rolled_back.insert(ns.to_string(), hashes);
            }
        }
        Ok(())
    }

    pub fn reload_trusted_keys(&self) -> Result<(), Problem> {
        let mut inner = self.inner.lock().unwrap();
        self.load_trusted_keys_locked(&mut inner)
    }

    pub fn reload_local_overrides(&self) -> Result<(), Problem> {
        let mut inner = self.inner.lock().unwrap();
        self.load_local_overrides_locked(&mut inner)
    }

    pub fn add_trusted_key(&self, key_id: String, pubkey_pem: &str) -> Result<(), Problem> {
        if !is_safe_identifier(&key_id, 128) {
            return Err(Problem::invalid("invalid key_id"));
        }
        let normalized = normalize_pubkey_pem(pubkey_pem)?;
        let mut inner = self.inner.lock().unwrap();
        inner.trusted_keys.insert(key_id, normalized);
        Ok(())
    }

    pub fn verify_and_apply(
        &self,
        bundle_json_str: &str,
        now_ms: u64,
        force_resolve: bool,
    ) -> ConfigApplyResult {
        let mk_err = |status: ConfigApplyStatus, msg: String| ConfigApplyResult {
            status,
            message: msg,
            applied: None,
            conflict: None,
        };

        if !Self::sync_enabled() {
            return mk_err(ConfigApplyStatus::SyncDisabled, "sync_disabled".into());
        }
        if bundle_json_str.len() > MAX_CONFIG_BUNDLE_BYTES {
            return mk_err(
                ConfigApplyStatus::SchemaRejected,
                "config bundle exceeds 256 KiB limit".into(),
            );
        }

        let parsed =
            parse_json_strict(bundle_json_str, MAX_CONFIG_BUNDLE_BYTES, MAX_CONFIG_JSON_DEPTH + 1);
        if !parsed.ok {
            let st = if parsed.depth_exceeded || parsed.size_exceeded {
                ConfigApplyStatus::SchemaRejected
            } else {
                ConfigApplyStatus::InvalidFormat
            };
            return mk_err(st, parsed.error);
        }

        let bundle = match extract_bundle_from_json(&parsed.value) {
            Ok(b) => b,
            Err((st, err)) => return mk_err(st, err),
        };

        let valid = validate_config_bundle_data(&bundle.ns, &bundle.data);
        if !valid.ok {
            return mk_err(ConfigApplyStatus::SchemaRejected, valid.reason);
        }

        let canonical = canonical_unsigned_bundle_json(&bundle);
        let computed = sha256_hex(canonical.as_bytes());
        if !constant_time_equal(computed.as_bytes(), bundle.sha256.as_bytes()) {
            return mk_err(
                ConfigApplyStatus::InvalidSignature,
                "bundle sha256 does not match canonical unsigned payload".into(),
            );
        }

        let Some(sig_bytes) = hex_decode(&bundle.ed25519_sig).filter(|b| b.len() == 64) else {
            return mk_err(
                ConfigApplyStatus::InvalidSignature,
                "malformed ed25519_sig hex encoding".into(),
            );
        };

        let mut inner = self.inner.lock().unwrap();
        let Some(pubkey_pem) = inner.trusted_keys.get(&bundle.key_id).cloned() else {
            return mk_err(
                ConfigApplyStatus::UntrustedKey,
                format!("untrusted or unknown key_id '{}'", bundle.key_id),
            );
        };

        if !HostIdentity::ed25519_verify(
            &pubkey_pem,
            CONFIG_BUNDLE_SIGN_DOMAIN,
            canonical.as_bytes(),
            &sig_bytes,
        ) {
            return mk_err(
                ConfigApplyStatus::InvalidSignature,
                "Ed25519 signature verification failed".into(),
            );
        }

        if now_ms >= bundle.expires_at_ms {
            return mk_err(ConfigApplyStatus::Expired, "config bundle expired".into());
        }

        let was_rolled_back = inner
            .rolled_back
            .get(&bundle.ns)
            .is_some_and(|hashes| hashes.contains(&bundle.sha256));
        if was_rolled_back && !force_resolve {
            return mk_err(
                ConfigApplyStatus::StaleRevision,
                format!(
                    "revision {} was rolled back on this host; publish a newer revision, or apply this one with force",
                    bundle.revision
                ),
            );
        }

        let prev_bundle = inner.active.get(&bundle.ns).cloned();
        if let Some(current) = prev_bundle.as_ref() {
            if bundle.revision <= current.revision {
                return mk_err(
                    ConfigApplyStatus::StaleRevision,
                    format!(
                        "incoming revision {} is not greater than active revision {}",
                        bundle.revision, current.revision
                    ),
                );
            }
            if !force_resolve && bundle.parent_sha256 != current.sha256 {
                let mut diff_keys = Vec::new();
                collect_diff_keys(&current.data, &bundle.data, "", &mut diff_keys);
                let conflict = ConfigConflict {
                    ns: bundle.ns.clone(),
                    current_revision: current.revision,
                    current_sha256: current.sha256.clone(),
                    incoming_revision: bundle.revision,
                    incoming_sha256: bundle.sha256.clone(),
                    incoming_parent_sha256: bundle.parent_sha256.clone(),
                    incoming_publisher: bundle.publisher.clone(),
                    incoming_key_id: bundle.key_id.clone(),
                    diff_keys,
                };
                if let Err(e) = self.ensure_storage_dirs().and_then(|_| {
                    let mut s = serde_json::to_string_pretty(&conflict_to_json(&conflict))
                        .unwrap_or_default();
                    s.push('\n');
                    write_file_atomic_mode(&self.conflict_path(&bundle.ns), s.as_bytes(), 0o600)
                }) {
                    return mk_err(
                        ConfigApplyStatus::IoError,
                        format!("failed to persist conflict metadata: {e}"),
                    );
                }
                inner.conflicts.insert(bundle.ns.clone(), conflict.clone());
                return ConfigApplyResult {
                    status: ConfigApplyStatus::Conflict,
                    message: "divergent parent_sha256 detected; manual resolution required".into(),
                    applied: None,
                    conflict: Some(conflict),
                };
            }
        }

        let persist = self.ensure_storage_dirs().and_then(|_| {
            if let Some(prev) = prev_bundle.as_ref() {
                let mut prev_json =
                    serde_json::to_string_pretty(&bundle_to_json(prev)).unwrap_or_default();
                prev_json.push('\n');
                write_file_atomic_mode(
                    &self.last_good_path(&bundle.ns),
                    prev_json.as_bytes(),
                    0o600,
                )?;
            }
            let mut next_json =
                serde_json::to_string_pretty(&bundle_to_json(&bundle)).unwrap_or_default();
            next_json.push('\n');
            write_file_atomic_mode(&self.active_path(&bundle.ns), next_json.as_bytes(), 0o600)?;
            let _ = fs::remove_file(self.conflict_path(&bundle.ns));
            Ok(())
        });
        if persist.is_ok() && was_rolled_back {
            // An operator applied it again on purpose.
            if let Some(hashes) = inner.rolled_back.get_mut(&bundle.ns) {
                hashes.retain(|h| h != &bundle.sha256);
                let _ = self.save_rolled_back(&bundle.ns, hashes);
            }
        }

        if let Err(e) = persist {
            return mk_err(
                ConfigApplyStatus::IoError,
                format!("failed to persist config bundle: {e}"),
            );
        }

        if let Some(prev) = prev_bundle {
            inner.last_good.insert(bundle.ns.clone(), prev);
        }
        inner.conflicts.remove(&bundle.ns);
        inner.active.insert(bundle.ns.clone(), bundle.clone());

        ConfigApplyResult {
            status: ConfigApplyStatus::Applied,
            message: "applied".into(),
            applied: Some(bundle),
            conflict: None,
        }
    }

    fn effective_config_locked(&self, inner: &StoreInner, ns: &str) -> EffectiveConfig {
        let mut data = Map::new();
        let mut origins = BTreeMap::new();
        if let Some(b) = inner.active.get(ns) {
            let mesh_origin = format!("mesh:{}:rev{}", b.publisher, b.revision);
            if let Some(obj) = b.data.as_object() {
                for (k, v) in obj {
                    data.insert(k.clone(), v.clone());
                    origins.insert(k.clone(), mesh_origin.clone());
                }
            }
        }
        if let Some(ov) = inner.local_overrides.get(ns).and_then(|v| v.as_object()) {
            for (k, v) in ov {
                data.insert(k.clone(), v.clone());
                origins.insert(k.clone(), "local_override".to_string());
            }
        }
        EffectiveConfig {
            ns: ns.to_string(),
            data: Value::Object(data),
            origins,
        }
    }

    pub fn effective_config(&self, ns: &str) -> Result<EffectiveConfig, Problem> {
        if !is_allowed_config_namespace(ns) {
            return Err(Problem::invalid(format!("unknown config namespace '{ns}'")));
        }
        let inner = self.inner.lock().unwrap();
        Ok(self.effective_config_locked(&inner, ns))
    }

    pub fn rollback(&self, ns: &str) -> Result<(), Problem> {
        if !is_allowed_config_namespace(ns) {
            return Err(Problem::invalid(format!("unknown config namespace '{ns}'")));
        }
        let mut inner = self.inner.lock().unwrap();
        let Some(restored) = inner.last_good.get(ns).cloned() else {
            return Err(Problem::missing(format!(
                "no last_good bundle available for namespace '{ns}'"
            )));
        };
        self.ensure_storage_dirs()?;
        // Record what is being replaced before replacing it, so that a
        // crash between the two cannot leave it free to return.
        if let Some(replaced) = inner.active.get(ns).map(|b| b.sha256.clone()) {
            let hashes = inner.rolled_back.entry(ns.to_string()).or_default();
            if !hashes.contains(&replaced) {
                hashes.push(replaced);
                if hashes.len() > ROLLED_BACK_MAX {
                    let excess = hashes.len() - ROLLED_BACK_MAX;
                    hashes.drain(..excess);
                }
            }
            let hashes = hashes.clone();
            self.save_rolled_back(ns, &hashes)?;
        }
        let mut s = serde_json::to_string_pretty(&bundle_to_json(&restored)).unwrap_or_default();
        s.push('\n');
        write_file_atomic_mode(&self.active_path(ns), s.as_bytes(), 0o600)?;
        let _ = fs::remove_file(self.last_good_path(ns));
        let _ = fs::remove_file(self.conflict_path(ns));

        inner.active.insert(ns.to_string(), restored);
        inner.last_good.remove(ns);
        inner.conflicts.remove(ns);
        Ok(())
    }

    pub fn active_bundle(&self, ns: &str) -> Option<MeshConfigBundle> {
        self.inner.lock().unwrap().active.get(ns).cloned()
    }

    pub fn last_good_bundle(&self, ns: &str) -> Option<MeshConfigBundle> {
        self.inner.lock().unwrap().last_good.get(ns).cloned()
    }

    pub fn pending_conflict(&self, ns: &str) -> Option<ConfigConflict> {
        self.inner.lock().unwrap().conflicts.get(ns).cloned()
    }

    pub fn status_json(&self) -> Value {
        let inner = self.inner.lock().unwrap();
        let trusted_key_ids: Vec<&String> = inner.trusted_keys.keys().collect();
        let mut namespaces = Map::new();
        let mut effective_all = Map::new();

        for ns in ALLOWED_CONFIG_NAMESPACES {
            let mut ns_obj = Map::new();
            if let Some(b) = inner.active.get(ns) {
                ns_obj.insert("active".into(), Value::Bool(true));
                ns_obj.insert("revision".into(), json!(b.revision));
                ns_obj.insert("sha256".into(), json!(b.sha256));
                ns_obj.insert("parent_sha256".into(), json!(b.parent_sha256));
                ns_obj.insert("publisher".into(), json!(b.publisher));
                ns_obj.insert("key_id".into(), json!(b.key_id));
                ns_obj.insert("issued_at_ms".into(), json!(b.issued_at_ms));
                ns_obj.insert("expires_at_ms".into(), json!(b.expires_at_ms));
            } else {
                ns_obj.insert("active".into(), Value::Bool(false));
                ns_obj.insert("revision".into(), json!(0u64));
                ns_obj.insert("sha256".into(), json!(""));
                ns_obj.insert("parent_sha256".into(), json!(""));
                ns_obj.insert("publisher".into(), json!(""));
                ns_obj.insert("key_id".into(), json!(""));
                ns_obj.insert("issued_at_ms".into(), json!(0u64));
                ns_obj.insert("expires_at_ms".into(), json!(0u64));
            }

            if let Some(lg) = inner.last_good.get(ns) {
                ns_obj.insert("has_last_good".into(), Value::Bool(true));
                ns_obj.insert("last_good_revision".into(), json!(lg.revision));
            } else {
                ns_obj.insert("has_last_good".into(), Value::Bool(false));
                ns_obj.insert("last_good_revision".into(), json!(0u64));
            }

            let eff = self.effective_config_locked(&inner, ns);
            let origins: Map<String, Value> = eff
                .origins
                .iter()
                .map(|(k, v)| (k.clone(), Value::String(v.clone())))
                .collect();
            ns_obj.insert("effective_data".into(), eff.data.clone());
            ns_obj.insert("effective_origins".into(), Value::Object(origins.clone()));

            let ov_keys: Vec<String> = inner
                .local_overrides
                .get(ns)
                .and_then(|v| v.as_object())
                .map(|m| m.keys().cloned().collect())
                .unwrap_or_default();
            ns_obj.insert("local_override_keys".into(), json!(ov_keys));
            namespaces.insert(ns.into(), Value::Object(ns_obj));

            effective_all.insert(
                ns.into(),
                json!({
                    "data": eff.data,
                    "origins": Value::Object(origins),
                }),
            );
        }

        let conflicts: Vec<Value> = inner.conflicts.values().map(conflict_to_json).collect();

        json!({
            "sync_enabled": Self::sync_enabled(),
            "trusted_keys_source": inner.trusted_keys_source,
            "trusted_key_ids": trusted_key_ids,
            "namespaces": Value::Object(namespaces),
            "effective_config": Value::Object(effective_all),
            "conflicts": conflicts,
        })
    }
}

#[allow(dead_code)]
fn _keep_error_code_import(_: ErrorCode) {}
