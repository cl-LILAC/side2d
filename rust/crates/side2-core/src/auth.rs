//! Scoped capability token store (`<state_dir>/tokens.json`, mode 0600).
//! Exact on-disk schema v1 parity with `daemon/auth.{hpp,cpp}` (without retired
//! Phone v1 auto-import shims).

use std::fs;
use std::path::{Path, PathBuf};

use rand::RngCore;
use serde::{Deserialize, Serialize};
use side2_proto::Problem;
use subtle::ConstantTimeEq;

use crate::config_store::sha256_hex;
use crate::fs_util::{atomic_file, private_directory};
use crate::ops::{format_scopes, parse_scopes, CallerContext, Scope};

const TOKENS_SCHEMA_VERSION: u32 = 1;
const MAX_TOKENS_FILE_BYTES: usize = 4 * 1024 * 1024;
pub const DEFAULT_LAST_USED_FLUSH_INTERVAL_MS: u64 = 60_000;

pub fn ct_equal(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    bool::from(a.ct_eq(b))
}

fn random_hex(num_bytes: usize) -> String {
    let mut raw = vec![0u8; num_bytes];
    rand::rngs::OsRng.fill_bytes(&mut raw);
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(num_bytes * 2);
    for b in raw {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0xf) as usize] as char);
    }
    out
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct TokenRecord {
    pub token_id: String,
    pub label: String,
    pub scopes: u64,
    #[serde(default)]
    pub v1_only: bool,
    #[serde(default)]
    pub allowed_hosts: Vec<String>,
    #[serde(default)]
    pub allowed_space_ids: Vec<u64>,
    #[serde(default)]
    pub allowed_session_ids: Vec<u64>,
    #[serde(default)]
    pub created_at_ms: u64,
    #[serde(default)]
    pub expires_at_ms: u64,
    #[serde(default)]
    pub revoked_at_ms: u64,
    #[serde(default)]
    pub last_used_at_ms: u64,
}

#[derive(Debug, Clone, Default)]
pub struct TokenIssueRequest {
    pub label: String,
    pub scopes: u64,
    pub v1_only: bool,
    pub allowed_hosts: Vec<String>,
    pub allowed_space_ids: Vec<u64>,
    pub allowed_session_ids: Vec<u64>,
    pub expires_at_ms: u64,
    pub ttl_ms: u64,
}

#[derive(Debug, Clone)]
pub struct TokenIssueResult {
    pub record: TokenRecord,
    pub secret: String,
}

#[derive(Debug, Clone)]
struct StoredToken {
    meta: TokenRecord,
    sha256_hash: String,
}

fn is_record_active(rec: &TokenRecord, now_ms: u64) -> bool {
    if rec.revoked_at_ms > 0 {
        return false;
    }
    if rec.expires_at_ms > 0 && now_ms >= rec.expires_at_ms {
        return false;
    }
    true
}

pub struct AuthStore {
    state_dir: PathBuf,
    path: PathBuf,
    last_used_flush_interval_ms: u64,
    legacy_phone_imported: bool,
    dirty: bool,
    last_flush_ms: u64,
    tokens: Vec<StoredToken>,
}

impl AuthStore {
    pub fn open(state_dir: impl AsRef<Path>) -> Result<Self, Problem> {
        Self::open_with_flush_interval(state_dir, DEFAULT_LAST_USED_FLUSH_INTERVAL_MS)
    }

    pub fn open_with_flush_interval(
        state_dir: impl AsRef<Path>,
        last_used_flush_interval_ms: u64,
    ) -> Result<Self, Problem> {
        let dir = state_dir.as_ref().to_path_buf();
        let path = dir.join("tokens.json");
        let mut store = Self {
            state_dir: dir,
            path,
            last_used_flush_interval_ms,
            legacy_phone_imported: false,
            dirty: false,
            last_flush_ms: 0,
            tokens: Vec::new(),
        };
        store.load()?;
        Ok(store)
    }

    pub fn path(&self) -> &Path {
        &self.path
    }

    fn load(&mut self) -> Result<(), Problem> {
        self.tokens.clear();
        self.legacy_phone_imported = false;
        self.dirty = false;

        let meta = match fs::symlink_metadata(&self.path) {
            Ok(m) => m,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(()),
            Err(e) => return Err(Problem::io(format!("stat tokens.json: {e}"))),
        };
        if !meta.file_type().is_file() {
            return Err(Problem::invalid("tokens.json must be a regular file"));
        }
        if meta.len() as usize > MAX_TOKENS_FILE_BYTES {
            return Err(Problem::limit("tokens.json exceeds size limit"));
        }
        let raw = fs::read_to_string(&self.path)
            .map_err(|e| Problem::io(format!("read tokens.json: {e}")))?;
        let doc: serde_json::Value = serde_json::from_str(&raw)
            .map_err(|e| Problem::invalid(format!("corrupt tokens.json: {e}")))?;
        let Some(obj) = doc.as_object() else {
            return Err(Problem::invalid("tokens.json root must be an object"));
        };
        self.legacy_phone_imported = obj
            .get("legacy_phone_imported")
            .and_then(|v| v.as_bool())
            .unwrap_or(false);

        if let Some(arr) = obj.get("tokens") {
            let Some(items) = arr.as_array() else {
                return Err(Problem::invalid("tokens.json 'tokens' must be array"));
            };
            for item in items {
                let Some(it) = item.as_object() else {
                    return Err(Problem::invalid("token entry must be object"));
                };
                let token_id = it
                    .get("token_id")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| Problem::invalid("missing token_id"))?
                    .to_string();
                let label = it
                    .get("label")
                    .and_then(|v| v.as_str())
                    .unwrap_or(&token_id)
                    .to_string();
                let sha256_hash = it
                    .get("sha256_hash")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| Problem::invalid("missing sha256_hash"))?
                    .to_string();
                let scopes = if let Some(n) = it.get("scopes").and_then(|v| v.as_u64()) {
                    n
                } else if let Some(s) = it.get("scopes_text").and_then(|v| v.as_str()) {
                    parse_scopes(s)
                } else {
                    Scope::NONE
                };
                let v1_only = it
                    .get("v1_only")
                    .and_then(|v| v.as_bool())
                    .unwrap_or(false);
                let allowed_hosts = it
                    .get("allowed_hosts")
                    .and_then(|v| v.as_array())
                    .map(|a| {
                        a.iter()
                            .filter_map(|v| v.as_str().map(str::to_string))
                            .collect()
                    })
                    .unwrap_or_default();
                let allowed_space_ids = it
                    .get("allowed_space_ids")
                    .and_then(|v| v.as_array())
                    .map(|a| a.iter().filter_map(|v| v.as_u64()).collect())
                    .unwrap_or_default();
                let allowed_session_ids = it
                    .get("allowed_session_ids")
                    .and_then(|v| v.as_array())
                    .map(|a| a.iter().filter_map(|v| v.as_u64()).collect())
                    .unwrap_or_default();
                let created_at_ms = it
                    .get("created_at_ms")
                    .and_then(|v| v.as_u64())
                    .unwrap_or(0);
                let expires_at_ms = it
                    .get("expires_at_ms")
                    .and_then(|v| v.as_u64())
                    .unwrap_or(0);
                let revoked_at_ms = it
                    .get("revoked_at_ms")
                    .and_then(|v| v.as_u64())
                    .unwrap_or(0);
                let last_used_at_ms = it
                    .get("last_used_at_ms")
                    .and_then(|v| v.as_u64())
                    .unwrap_or(0);
                self.tokens.push(StoredToken {
                    meta: TokenRecord {
                        token_id,
                        label,
                        scopes,
                        v1_only,
                        allowed_hosts,
                        allowed_space_ids,
                        allowed_session_ids,
                        created_at_ms,
                        expires_at_ms,
                        revoked_at_ms,
                        last_used_at_ms,
                    },
                    sha256_hash,
                });
            }
        }
        Ok(())
    }

    fn save(&mut self) -> Result<(), Problem> {
        private_directory(&self.state_dir)?;
        let arr: Vec<serde_json::Value> = self
            .tokens
            .iter()
            .map(|st| {
                serde_json::json!({
                    "token_id": st.meta.token_id,
                    "label": st.meta.label,
                    "sha256_hash": st.sha256_hash,
                    "scopes": st.meta.scopes,
                    "scopes_text": format_scopes(st.meta.scopes),
                    "v1_only": st.meta.v1_only,
                    "allowed_hosts": st.meta.allowed_hosts,
                    "allowed_space_ids": st.meta.allowed_space_ids,
                    "allowed_session_ids": st.meta.allowed_session_ids,
                    "created_at_ms": st.meta.created_at_ms,
                    "expires_at_ms": st.meta.expires_at_ms,
                    "revoked_at_ms": st.meta.revoked_at_ms,
                    "last_used_at_ms": st.meta.last_used_at_ms,
                })
            })
            .collect();
        let doc = serde_json::json!({
            "schema_version": TOKENS_SCHEMA_VERSION,
            "legacy_phone_imported": self.legacy_phone_imported,
            "tokens": arr,
        });
        let mut s = serde_json::to_string_pretty(&doc)
            .map_err(|e| Problem::io(format!("serialize tokens.json: {e}")))?;
        s.push('\n');
        atomic_file(&self.path, s.as_bytes())?;
        self.dirty = false;
        Ok(())
    }

    fn generate_unique_token_id(&self) -> Result<String, Problem> {
        for _ in 0..32 {
            let cand = random_hex(6);
            if !self.tokens.iter().any(|t| t.meta.token_id == cand) {
                return Ok(cand);
            }
        }
        Err(Problem::io("failed to allocate unique token_id"))
    }

    pub fn issue_token(
        &mut self,
        req: &TokenIssueRequest,
        now_ms: u64,
    ) -> Result<TokenIssueResult, Problem> {
        let token_id = self.generate_unique_token_id()?;
        let rand_secret = random_hex(32);
        let plaintext = format!("s2t_{token_id}_{rand_secret}");
        let expires_at_ms = if req.expires_at_ms > 0 {
            req.expires_at_ms
        } else if req.ttl_ms > 0 {
            now_ms.saturating_add(req.ttl_ms)
        } else {
            0
        };
        let meta = TokenRecord {
            token_id: token_id.clone(),
            label: if req.label.is_empty() {
                token_id
            } else {
                req.label.clone()
            },
            scopes: req.scopes,
            v1_only: req.v1_only,
            allowed_hosts: req.allowed_hosts.clone(),
            allowed_space_ids: req.allowed_space_ids.clone(),
            allowed_session_ids: req.allowed_session_ids.clone(),
            created_at_ms: now_ms,
            expires_at_ms,
            revoked_at_ms: 0,
            last_used_at_ms: 0,
        };
        let hash = sha256_hex(plaintext.as_bytes());
        self.tokens.push(StoredToken {
            meta: meta.clone(),
            sha256_hash: hash,
        });
        self.save()?;
        self.last_flush_ms = now_ms;
        Ok(TokenIssueResult {
            record: meta,
            secret: plaintext,
        })
    }

    pub fn verify_token(
        &mut self,
        secret: &str,
        now_ms: u64,
        for_v2_or_mesh: bool,
    ) -> Option<CallerContext> {
        if secret.is_empty() {
            return None;
        }
        let presented_hash = sha256_hex(secret.as_bytes());
        // Full scan without early-out to avoid slot-index timing leaks.
        let mut matched_idx: Option<usize> = None;
        for (idx, t) in self.tokens.iter().enumerate() {
            if ct_equal(t.sha256_hash.as_bytes(), presented_hash.as_bytes()) {
                matched_idx = Some(idx);
            }
        }
        let idx = matched_idx?;
        if !is_record_active(&self.tokens[idx].meta, now_ms) {
            return None;
        }
        if for_v2_or_mesh && self.tokens[idx].meta.v1_only {
            return None;
        }
        let prev_used = self.tokens[idx].meta.last_used_at_ms;
        let should_flush = if now_ms > prev_used {
            self.tokens[idx].meta.last_used_at_ms = now_ms;
            self.dirty = true;
            prev_used == 0
                || self.last_used_flush_interval_ms == 0
                || (now_ms >= self.last_flush_ms
                    && now_ms - self.last_flush_ms >= self.last_used_flush_interval_ms)
        } else {
            false
        };
        let meta = self.tokens[idx].meta.clone();
        if should_flush {
            let _ = self.save();
            self.last_flush_ms = now_ms;
        }
        Some(CallerContext {
            principal: format!("token:{}", meta.label),
            auth_kind: if meta.v1_only {
                "legacy-v1-token".into()
            } else {
                "bearer-token".into()
            },
            scopes: meta.scopes,
            conn_generation: 0,
            req_id: 0,
            op_id: String::new(),
            token_id: meta.token_id,
            expires_at_ms: meta.expires_at_ms,
            v1_only: meta.v1_only,
            allowed_hosts: meta.allowed_hosts,
            allowed_space_ids: meta.allowed_space_ids,
            allowed_session_ids: meta.allowed_session_ids,
        })
    }

    pub fn revoke_token(&mut self, token_id: &str, now_ms: u64) -> Result<bool, Problem> {
        for t in &mut self.tokens {
            if t.meta.token_id == token_id {
                if t.meta.revoked_at_ms > 0 {
                    return Ok(false);
                }
                t.meta.revoked_at_ms = if now_ms > 0 { now_ms } else { 1 };
                self.save()?;
                self.last_flush_ms = now_ms;
                return Ok(true);
            }
        }
        Ok(false)
    }

    pub fn list_tokens(&self) -> Vec<TokenRecord> {
        self.tokens.iter().map(|t| t.meta.clone()).collect()
    }

    pub fn get_token(&self, token_id: &str) -> Option<TokenRecord> {
        self.tokens
            .iter()
            .find(|t| t.meta.token_id == token_id)
            .map(|t| t.meta.clone())
    }

    pub fn is_token_active(&self, token_id: &str, now_ms: u64) -> bool {
        self.tokens
            .iter()
            .find(|t| t.meta.token_id == token_id)
            .is_some_and(|t| is_record_active(&t.meta, now_ms))
    }

    pub fn flush_if_dirty(&mut self) {
        if self.dirty {
            let _ = self.save();
        }
    }
}

impl Drop for AuthStore {
    fn drop(&mut self) {
        self.flush_if_dirty();
    }
}
