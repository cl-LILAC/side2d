//! What reaches the disk, and when, as the workspace changes.

use std::fs;
use std::os::unix::fs::DirBuilderExt;
use std::path::PathBuf;

use side2_core::WorkspaceStore;
use side2_proto::{SpaceCreate, SpaceId, TabCreate, TabSelect};

struct Dir(PathBuf);

impl Drop for Dir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn dir(name: &str) -> Dir {
    let path = std::env::temp_dir().join(format!(
        "side2-persist-{}-{name}",
        side2_crypto::random_hex(6)
    ));
    fs::DirBuilder::new().mode(0o700).create(&path).unwrap();
    Dir(path)
}

fn space(store: &mut WorkspaceStore, name: &str) -> SpaceId {
    store
        .space_create(
            &SpaceCreate {
                name: name.into(),
                cwd: "/tmp".into(),
                ..Default::default()
            },
            true,
        )
        .unwrap()
        .space_id
}

fn mirror(dir: &Dir, name: &str) -> serde_json::Value {
    serde_json::from_str(&fs::read_to_string(dir.0.join(name)).unwrap()).unwrap()
}

#[test]
fn a_structural_change_is_on_disk_when_it_returns() {
    let d = dir("structural");
    let mut store = WorkspaceStore::open(&d.0).unwrap();
    let first = space(&mut store, "one");
    let second = space(&mut store, "two");
    let rev = store.workspace().workspace_rev;

    // The mirror is current and the backup holds the state before it.
    let names = |v: &serde_json::Value| -> Vec<String> {
        v["spaces"]
            .as_array()
            .unwrap()
            .iter()
            .map(|s| s["name"].as_str().unwrap().to_string())
            .collect()
    };
    assert_eq!(names(&mirror(&d, "workspace.json")), ["one", "two"]);
    assert_eq!(names(&mirror(&d, "workspace.json.bak")), ["one"]);

    // A crash now loses nothing: reopen without running the destructor.
    std::mem::forget(store);
    fs::remove_file(d.0.join("lock")).unwrap();
    let reopened = WorkspaceStore::open(&d.0).unwrap();
    assert_eq!(reopened.workspace().workspace_rev, rev);
    let ids: Vec<SpaceId> = reopened.workspace().spaces.iter().map(|s| s.space_id).collect();
    assert_eq!(ids, [first, second]);
}

#[test]
fn a_selection_is_written_later_and_at_shutdown() {
    let d = dir("focus");
    let mut store = WorkspaceStore::open(&d.0).unwrap();
    let first = space(&mut store, "one");
    let second = space(&mut store, "two");
    assert_eq!(store.workspace().active_space_id, second);
    let before = fs::read(d.0.join("workspace")).unwrap();
    let rev = store.workspace().workspace_rev;

    // Visible to clients at once, with a new revision, but not yet written.
    let seen = store.space_select(first).unwrap();
    assert_eq!(seen.active_space_id, first);
    assert_eq!(seen.workspace_rev, rev + 1);
    assert_eq!(fs::read(d.0.join("workspace")).unwrap(), before);
    store.flush_focus(false);
    assert_eq!(fs::read(d.0.join("workspace")).unwrap(), before, "written before it was due");

    // A clean shutdown writes it.
    drop(store);
    let reopened = WorkspaceStore::open(&d.0).unwrap();
    assert_eq!(reopened.workspace().active_space_id, first);
    assert_eq!(reopened.workspace().workspace_rev, rev + 1);
}

#[test]
fn a_structural_change_carries_a_pending_selection_with_it() {
    let d = dir("carry");
    let mut store = WorkspaceStore::open(&d.0).unwrap();
    let first = space(&mut store, "one");
    let tab_a = store
        .tab_create(&TabCreate { space_id: first, title: "a".into(), ..tab() }, true)
        .unwrap()
        .tab_id;
    let _tab_b = store
        .tab_create(&TabCreate { space_id: first, title: "b".into(), ..tab() }, true)
        .unwrap();
    store
        .tab_select(&TabSelect { space_id: first, tab_id: tab_a })
        .unwrap();
    let second = space(&mut store, "two");
    let _ = second;

    std::mem::forget(store);
    fs::remove_file(d.0.join("lock")).unwrap();
    let reopened = WorkspaceStore::open(&d.0).unwrap();
    let one = reopened
        .workspace()
        .spaces
        .iter()
        .find(|s| s.space_id == first)
        .unwrap();
    assert_eq!(one.active_tab_id, tab_a);
}

fn tab() -> TabCreate {
    TabCreate {
        nodes: vec![side2_proto::SplitNode {
            kind: side2_proto::PaneKind::Editor,
            ..Default::default()
        }],
        ..Default::default()
    }
}
