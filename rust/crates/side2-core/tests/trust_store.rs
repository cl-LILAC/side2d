//! `update_trust.json` is written by the daemon and by the updater, which
//! are separate processes. Neither may lose what the other wrote.

use std::fs;
use std::os::unix::fs::DirBuilderExt;
use std::path::PathBuf;

use side2_core::ReleaseTrustStore;

struct Dir(PathBuf);

impl Drop for Dir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn dir(name: &str) -> Dir {
    let path = std::env::temp_dir().join(format!(
        "side2-trust-{}-{name}",
        side2_crypto::random_hex(6)
    ));
    fs::DirBuilder::new().mode(0o700).create(&path).unwrap();
    Dir(path)
}

const A: &str = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
const B: &str = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

#[test]
fn two_writers_keep_each_others_entries() {
    let d = dir("writers");
    // The daemon opens the file at startup and keeps its copy in memory.
    let daemon = ReleaseTrustStore::open(&d.0).unwrap();
    // The updater quarantines a build while the daemon runs.
    let updater = ReleaseTrustStore::new(&d.0).unwrap();
    updater.quarantine_sha256(A, "probe failed", 1_000, 0, "").unwrap();

    // The daemon sees it without a restart.
    assert!(daemon.is_quarantined(A));
    // And a later write by the daemon does not drop it.
    daemon.quarantine_sha256(B, "bad signature", 2_000, 0, "").unwrap();
    let fresh = ReleaseTrustStore::open(&d.0).unwrap();
    assert!(fresh.is_quarantined(A) && fresh.is_quarantined(B));

    // Lifting one leaves the other.
    assert!(updater.release_quarantine(A, "operator", 3_000).unwrap());
    assert!(!updater.release_quarantine(A, "operator", 3_001).unwrap());
    assert!(!daemon.is_quarantined(A));
    assert!(daemon.is_quarantined(B));
    let actions: Vec<String> = daemon.history().iter().map(|h| h.action.clone()).collect();
    assert_eq!(actions, ["quarantined", "quarantined", "unquarantined"]);
}

#[test]
fn unknown_fields_survive_a_write() {
    let d = dir("extra");
    fs::write(
        d.0.join("update_trust.json"),
        r#"{"schema_version":1,"custom_marker":"keep-me","highest_release_seq":{"stable":7}}"#,
    )
    .unwrap();
    let store = ReleaseTrustStore::open(&d.0).unwrap();
    store.quarantine_sha256(A, "x", 1, 0, "").unwrap();
    let doc: serde_json::Value =
        serde_json::from_str(&fs::read_to_string(d.0.join("update_trust.json")).unwrap()).unwrap();
    assert_eq!(doc["custom_marker"], "keep-me");
    assert_eq!(doc["highest_release_seq"]["stable"], 7);
    assert!(doc["quarantined"][A].is_object());
}

#[test]
fn a_damaged_file_is_never_replaced() {
    let d = dir("damaged");
    let store = ReleaseTrustStore::open(&d.0).unwrap();
    store.quarantine_sha256(A, "x", 1, 0, "").unwrap();
    let path = d.0.join("update_trust.json");
    let good = fs::read_to_string(&path).unwrap();
    let damaged = &good[..good.len() / 2];
    fs::write(&path, damaged).unwrap();

    // Opening fails rather than reporting an empty quarantine list.
    assert!(ReleaseTrustStore::open(&d.0).is_err());
    // A write is refused and leaves the file for an operator to repair.
    assert!(store.quarantine_sha256(B, "y", 2, 0, "").is_err());
    assert_eq!(fs::read_to_string(&path).unwrap(), damaged);
    // The running daemon keeps the last state it could read.
    assert!(store.is_quarantined(A));
}
