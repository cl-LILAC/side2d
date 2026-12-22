//! Pinned peers and atomic single-use invite store (`known_peers.json`, mode 0600),
//! matching C++ `KnownPeersStore` in `daemon/crypto.{hpp,cpp}`.

use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use std::sync::Mutex;

use serde_json::{json, Value};
use side2_proto::{ErrorCode, Problem};

use crate::{
    constant_time_equal, derive_short_code, random_hex, sha256_hex, short_fingerprint,
    spki_fingerprint_from_pubkey_pem, write_file_atomic_pub,
};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PeerPinRecord {
    pub peer_id: String,
    pub label: String,
    pub pubkey_pem: String,
    pub fingerprint: String,
    pub endpoints: Vec<String>,
    pub allowed_scopes: u64,
    pub paired_at_ms: u64,
    pub revoked_at_ms: u64,
}

impl PeerPinRecord {
    pub fn is_revoked(&self) -> bool {
        self.revoked_at_ms != 0
    }
    pub fn is_active(&self) -> bool {
        self.revoked_at_ms == 0
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MeshInvite {
    pub invite_id: String,
    pub label: String,
    pub secret_sha256: String,
    pub scopes: u64,
    pub created_at_ms: u64,
    pub expires_at_ms: u64,
    pub consumed: bool,
    pub consumed_at_ms: u64,
    pub consumed_by_fingerprint: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CreatedInvite {
    pub invite_id: String,
    pub one_time_secret_hex: String,
    pub inviter_fingerprint: String,
    pub short_code: String,
    pub expires_at_ms: u64,
}

struct Inner {
    peers: Vec<PeerPinRecord>,
    invites: Vec<MeshInvite>,
}

pub struct KnownPeersStore {
    state_dir: PathBuf,
    local_fingerprint: String,
    inner: Mutex<Inner>,
}

impl KnownPeersStore {
    pub fn new(state_dir: impl AsRef<Path>, local_fingerprint: impl Into<String>) -> Self {
        Self {
            state_dir: state_dir.as_ref().to_path_buf(),
            local_fingerprint: local_fingerprint.into(),
            inner: Mutex::new(Inner {
                peers: Vec::new(),
                invites: Vec::new(),
            }),
        }
    }

    pub fn open(
        state_dir: impl AsRef<Path>,
        local_fingerprint: impl Into<String>,
    ) -> Result<Self, Problem> {
        let store = Self::new(state_dir, local_fingerprint);
        store.load()?;
        Ok(store)
    }

    pub fn path(&self) -> PathBuf {
        self.state_dir.join("known_peers.json")
    }

    pub fn load(&self) -> Result<(), Problem> {
        let mut inner = self.inner.lock().unwrap();
        inner.peers.clear();
        inner.invites.clear();

        let p = self.path();
        let raw = match fs::read_to_string(&p) {
            Ok(s) => s,
            Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(()),
            Err(e) => return Err(Problem::io(format!("read {}: {e}", p.display()))),
        };
        let root: Value = serde_json::from_str(&raw)
            .map_err(|e| Problem::invalid(format!("failed to parse known_peers.json: {e}")))?;
        let obj = root
            .as_object()
            .ok_or_else(|| Problem::invalid("known_peers.json root must be object"))?;
        let schema = obj
            .get("schema_version")
            .and_then(|v| v.as_u64())
            .unwrap_or(0);
        if schema != 1 {
            return Err(Problem::new(
                ErrorCode::Version,
                "unsupported known_peers.json schema_version",
            ));
        }

        if let Some(jpeers) = obj.get("peers") {
            let arr = jpeers
                .as_array()
                .ok_or_else(|| Problem::invalid("known_peers.json peers must be array"))?;
            for jp in arr {
                let peer_id = jp
                    .get("peer_id")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| Problem::invalid("peer missing peer_id"))?
                    .to_string();
                let label = jp
                    .get("label")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                let pubkey_pem = jp
                    .get("pubkey_pem")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| Problem::invalid("peer missing pubkey_pem"))?
                    .to_string();
                let fingerprint = jp
                    .get("fingerprint")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| Problem::invalid("peer missing fingerprint"))?
                    .to_string();
                let endpoints = jp
                    .get("endpoints")
                    .and_then(|v| v.as_array())
                    .map(|a| {
                        a.iter()
                            .filter_map(|e| e.as_str().map(String::from))
                            .collect()
                    })
                    .unwrap_or_default();
                let allowed_scopes = jp
                    .get("allowed_scopes")
                    .and_then(|v| v.as_u64())
                    .unwrap_or(0);
                let paired_at_ms = jp.get("paired_at_ms").and_then(|v| v.as_u64()).unwrap_or(0);
                let revoked_at_ms = jp
                    .get("revoked_at_ms")
                    .and_then(|v| v.as_u64())
                    .unwrap_or(0);

                let computed_fp = spki_fingerprint_from_pubkey_pem(&pubkey_pem)?;
                if computed_fp != fingerprint {
                    return Err(Problem::invalid(format!(
                        "peer record fingerprint mismatch for {peer_id}"
                    )));
                }
                inner.peers.push(PeerPinRecord {
                    peer_id,
                    label,
                    pubkey_pem,
                    fingerprint,
                    endpoints,
                    allowed_scopes,
                    paired_at_ms,
                    revoked_at_ms,
                });
            }
        }

        if let Some(jinvites) = obj.get("invites") {
            let arr = jinvites
                .as_array()
                .ok_or_else(|| Problem::invalid("known_peers.json invites must be array"))?;
            for ji in arr {
                let invite_id = ji
                    .get("invite_id")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| Problem::invalid("invite missing invite_id"))?
                    .to_string();
                let secret_sha256 = ji
                    .get("secret_sha256")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| Problem::invalid("invite missing secret_sha256"))?
                    .to_string();
                inner.invites.push(MeshInvite {
                    invite_id,
                    label: ji
                        .get("label")
                        .and_then(|v| v.as_str())
                        .unwrap_or("")
                        .to_string(),
                    secret_sha256,
                    scopes: ji.get("scopes").and_then(|v| v.as_u64()).unwrap_or(0),
                    created_at_ms: ji
                        .get("created_at_ms")
                        .and_then(|v| v.as_u64())
                        .unwrap_or(0),
                    expires_at_ms: ji
                        .get("expires_at_ms")
                        .and_then(|v| v.as_u64())
                        .unwrap_or(0),
                    consumed: ji
                        .get("consumed")
                        .and_then(|v| v.as_bool())
                        .unwrap_or(false),
                    consumed_at_ms: ji
                        .get("consumed_at_ms")
                        .and_then(|v| v.as_u64())
                        .unwrap_or(0),
                    consumed_by_fingerprint: ji
                        .get("consumed_by_fingerprint")
                        .and_then(|v| v.as_str())
                        .unwrap_or("")
                        .to_string(),
                });
            }
        }
        Ok(())
    }

    fn save_locked(&self, inner: &Inner) -> Result<(), Problem> {
        let jpeers: Vec<Value> = inner
            .peers
            .iter()
            .map(|p| {
                json!({
                    "peer_id": p.peer_id,
                    "label": p.label,
                    "pubkey_pem": p.pubkey_pem,
                    "fingerprint": p.fingerprint,
                    "endpoints": p.endpoints,
                    "allowed_scopes": p.allowed_scopes,
                    "paired_at_ms": p.paired_at_ms,
                    "revoked_at_ms": p.revoked_at_ms,
                })
            })
            .collect();
        let jinvites: Vec<Value> = inner
            .invites
            .iter()
            .map(|inv| {
                json!({
                    "invite_id": inv.invite_id,
                    "label": inv.label,
                    "secret_sha256": inv.secret_sha256,
                    "scopes": inv.scopes,
                    "created_at_ms": inv.created_at_ms,
                    "expires_at_ms": inv.expires_at_ms,
                    "consumed": inv.consumed,
                    "consumed_at_ms": inv.consumed_at_ms,
                    "consumed_by_fingerprint": inv.consumed_by_fingerprint,
                })
            })
            .collect();
        let doc = json!({
            "schema_version": 1,
            "peers": jpeers,
            "invites": jinvites,
        });
        let mut s = serde_json::to_string_pretty(&doc)
            .map_err(|e| Problem::io(format!("serialize known_peers.json: {e}")))?;
        s.push('\n');
        write_file_atomic_pub(&self.path(), s.as_bytes(), 0o600)
    }

    pub fn save(&self) -> Result<(), Problem> {
        let inner = self.inner.lock().unwrap();
        self.save_locked(&inner)
    }

    pub fn create_invite(
        &self,
        label: &str,
        scopes: u64,
        ttl_ms: u64,
        now_ms: u64,
    ) -> Result<CreatedInvite, Problem> {
        if ttl_ms == 0 {
            return Err(Problem::invalid("invite ttl_ms must be positive"));
        }
        let mut inner = self.inner.lock().unwrap();
        let invite_id = format!("inv_{}", random_hex(12));
        let one_time_secret_hex = random_hex(32);
        let secret_sha256 = sha256_hex(one_time_secret_hex.as_bytes());
        let expires_at_ms = now_ms.saturating_add(ttl_ms);

        inner.invites.push(MeshInvite {
            invite_id: invite_id.clone(),
            label: label.to_string(),
            secret_sha256: secret_sha256.clone(),
            scopes,
            created_at_ms: now_ms,
            expires_at_ms,
            consumed: false,
            consumed_at_ms: 0,
            consumed_by_fingerprint: String::new(),
        });

        if let Err(e) = self.save_locked(&inner) {
            inner.invites.pop();
            return Err(e);
        }

        let short_code = derive_short_code(&self.local_fingerprint, &invite_id, &secret_sha256);
        Ok(CreatedInvite {
            invite_id,
            one_time_secret_hex,
            inviter_fingerprint: self.local_fingerprint.clone(),
            short_code,
            expires_at_ms,
        })
    }

    pub fn consume_invite(
        &self,
        invite_id: &str,
        secret_hex: &str,
        joiner_pubkey_pem: &str,
        joiner_label: &str,
        joiner_endpoints: &[String],
        now_ms: u64,
    ) -> Result<PeerPinRecord, Problem> {
        let mut inner = self.inner.lock().unwrap();
        let idx = inner
            .invites
            .iter()
            .position(|inv| inv.invite_id == invite_id)
            .ok_or_else(|| Problem::missing("invite not found"))?;
        if inner.invites[idx].consumed {
            return Err(Problem::invalid("invite already consumed"));
        }
        if now_ms >= inner.invites[idx].expires_at_ms {
            return Err(Problem::invalid("invite expired"));
        }
        let provided_hash = sha256_hex(secret_hex.as_bytes());
        if !constant_time_equal(
            provided_hash.as_bytes(),
            inner.invites[idx].secret_sha256.as_bytes(),
        ) {
            return Err(Problem::invalid("invalid invite secret"));
        }

        let fp = spki_fingerprint_from_pubkey_pem(joiner_pubkey_pem)?;

        let saved_invite = inner.invites[idx].clone();
        let saved_peers = inner.peers.clone();

        let inv_label = inner.invites[idx].label.clone();
        let inv_scopes = inner.invites[idx].scopes;
        inner.invites[idx].consumed = true;
        inner.invites[idx].consumed_at_ms = now_ms;
        inner.invites[idx].consumed_by_fingerprint = fp.clone();

        let eff_label = if joiner_label.is_empty() {
            inv_label
        } else {
            joiner_label.to_string()
        };
        let rec = if let Some(existing) = inner.peers.iter_mut().find(|p| p.fingerprint == fp) {
            existing.label = eff_label;
            existing.pubkey_pem = joiner_pubkey_pem.to_string();
            existing.endpoints = joiner_endpoints.to_vec();
            existing.allowed_scopes = inv_scopes;
            existing.paired_at_ms = now_ms;
            existing.revoked_at_ms = 0;
            existing.clone()
        } else {
            let rec = PeerPinRecord {
                peer_id: format!("peer-{}", short_fingerprint(&fp)),
                label: eff_label,
                pubkey_pem: joiner_pubkey_pem.to_string(),
                fingerprint: fp,
                endpoints: joiner_endpoints.to_vec(),
                allowed_scopes: inv_scopes,
                paired_at_ms: now_ms,
                revoked_at_ms: 0,
            };
            inner.peers.push(rec.clone());
            rec
        };

        if let Err(e) = self.save_locked(&inner) {
            inner.invites[idx] = saved_invite;
            inner.peers = saved_peers;
            return Err(e);
        }
        Ok(rec)
    }

    pub fn pin_peer(
        &self,
        label: &str,
        pubkey_pem: &str,
        endpoints: &[String],
        allowed_scopes: u64,
        now_ms: u64,
        peer_id_override: &str,
    ) -> Result<PeerPinRecord, Problem> {
        let fp = spki_fingerprint_from_pubkey_pem(pubkey_pem)?;
        let mut inner = self.inner.lock().unwrap();
        let saved_peers = inner.peers.clone();

        let rec = if let Some(existing) = inner.peers.iter_mut().find(|p| p.fingerprint == fp) {
            if !peer_id_override.is_empty() {
                existing.peer_id = peer_id_override.to_string();
            }
            existing.label = label.to_string();
            existing.pubkey_pem = pubkey_pem.to_string();
            existing.endpoints = endpoints.to_vec();
            existing.allowed_scopes = allowed_scopes;
            existing.paired_at_ms = now_ms;
            existing.revoked_at_ms = 0;
            existing.clone()
        } else {
            let peer_id = if peer_id_override.is_empty() {
                format!("peer-{}", short_fingerprint(&fp))
            } else {
                peer_id_override.to_string()
            };
            let rec = PeerPinRecord {
                peer_id,
                label: label.to_string(),
                pubkey_pem: pubkey_pem.to_string(),
                fingerprint: fp,
                endpoints: endpoints.to_vec(),
                allowed_scopes,
                paired_at_ms: now_ms,
                revoked_at_ms: 0,
            };
            inner.peers.push(rec.clone());
            rec
        };

        if let Err(e) = self.save_locked(&inner) {
            inner.peers = saved_peers;
            return Err(e);
        }
        Ok(rec)
    }

    pub fn revoke_peer(&self, peer_id_or_fp: &str, now_ms: u64) -> Result<bool, Problem> {
        if peer_id_or_fp.is_empty() {
            return Ok(false);
        }
        let mut inner = self.inner.lock().unwrap();
        let mut idx = inner
            .peers
            .iter()
            .position(|p| p.peer_id == peer_id_or_fp || p.fingerprint == peer_id_or_fp);
        if idx.is_none() && peer_id_or_fp.len() >= 8 {
            let matches: Vec<usize> = inner
                .peers
                .iter()
                .enumerate()
                .filter(|(_, p)| p.fingerprint.starts_with(peer_id_or_fp))
                .map(|(i, _)| i)
                .collect();
            if matches.len() == 1 {
                idx = Some(matches[0]);
            }
        }
        let Some(i) = idx else {
            return Ok(false);
        };
        let prev = inner.peers[i].revoked_at_ms;
        inner.peers[i].revoked_at_ms = if now_ms == 0 { 1 } else { now_ms };
        if let Err(e) = self.save_locked(&inner) {
            inner.peers[i].revoked_at_ms = prev;
            return Err(e);
        }
        Ok(true)
    }

    pub fn list_peers(&self, include_revoked: bool) -> Vec<PeerPinRecord> {
        let inner = self.inner.lock().unwrap();
        if include_revoked {
            inner.peers.clone()
        } else {
            inner
                .peers
                .iter()
                .filter(|p| p.is_active())
                .cloned()
                .collect()
        }
    }

    pub fn list_invites(&self, include_consumed: bool) -> Vec<MeshInvite> {
        let inner = self.inner.lock().unwrap();
        if include_consumed {
            inner.invites.clone()
        } else {
            inner
                .invites
                .iter()
                .filter(|inv| !inv.consumed)
                .cloned()
                .collect()
        }
    }

    pub fn find_active_peer_by_fingerprint(&self, fp: &str) -> Option<PeerPinRecord> {
        let inner = self.inner.lock().unwrap();
        inner
            .peers
            .iter()
            .find(|p| p.is_active() && constant_time_equal(p.fingerprint.as_bytes(), fp.as_bytes()))
            .cloned()
    }

    pub fn find_peer(&self, peer_id_or_fp: &str) -> Option<PeerPinRecord> {
        if peer_id_or_fp.is_empty() {
            return None;
        }
        let inner = self.inner.lock().unwrap();
        if let Some(p) = inner
            .peers
            .iter()
            .find(|p| p.peer_id == peer_id_or_fp || p.fingerprint == peer_id_or_fp)
        {
            return Some(p.clone());
        }
        if peer_id_or_fp.len() >= 8 {
            let matches: Vec<&PeerPinRecord> = inner
                .peers
                .iter()
                .filter(|p| p.fingerprint.starts_with(peer_id_or_fp))
                .collect();
            if matches.len() == 1 {
                return Some(matches[0].clone());
            }
        }
        None
    }
}
