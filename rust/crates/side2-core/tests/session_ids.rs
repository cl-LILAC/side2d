//! A client names session IDs when it places terminals in a tab. No value it
//! sends may wrap or exhaust the daemon's session allocator.

use std::fs;
use std::os::unix::fs::DirBuilderExt;
use std::path::PathBuf;

use side2_core::{WorkspaceStore, MAX_SESSION_ID, SESSION_ID_RESERVE_WINDOW};
use side2_proto::{PaneKind, SessionId, SpaceCreate, SplitNode, TabCreate};

struct Dir(PathBuf);

impl Drop for Dir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn store(name: &str) -> (Dir, WorkspaceStore, side2_proto::SpaceId) {
    let path = std::env::temp_dir().join(format!(
        "side2-session-ids-{}-{name}",
        side2_crypto::random_hex(6)
    ));
    fs::DirBuilder::new().mode(0o700).create(&path).unwrap();
    let dir = Dir(path);
    let mut store = WorkspaceStore::open(&dir.0).unwrap();
    let space = store
        .space_create(
            &SpaceCreate {
                name: "work".into(),
                cwd: "/tmp".into(),
                ..Default::default()
            },
            true,
        )
        .unwrap();
    (dir, store, space.space_id)
}

fn tab(space_id: side2_proto::SpaceId, sid: u64) -> TabCreate {
    TabCreate {
        space_id,
        title: "t".into(),
        nodes: vec![SplitNode {
            kind: PaneKind::Terminal,
            session_id: SessionId(sid),
            pane_name: "shell".into(),
            ..Default::default()
        }],
        ..Default::default()
    }
}

#[test]
fn out_of_range_session_ids_are_rejected_and_do_not_move_the_allocator() {
    let (_dir, mut store, space) = store("reject");
    let first = store.allocate_session_id().unwrap();
    for bad in [u64::MAX, u64::MAX - 1, MAX_SESSION_ID + 1] {
        assert!(store.tab_create(&tab(space, bad), true).is_err(), "{bad}");
    }
    let next = store.allocate_session_id().unwrap();
    assert_eq!(next, first + 1);
}

#[test]
fn a_named_session_id_is_skipped_by_later_allocations() {
    let (dir, mut store, space) = store("reserve");
    let first = store.allocate_session_id().unwrap();
    store.tab_create(&tab(space, first + 40), true).unwrap();
    assert_eq!(store.allocate_session_id().unwrap(), first + 41);
    drop(store);
    // The reservation survives a restart.
    let mut reopened = WorkspaceStore::open(&dir.0).unwrap();
    assert_eq!(reopened.allocate_session_id().unwrap(), first + 42);
}

#[test]
fn a_far_away_session_id_cannot_use_up_the_range() {
    let (_dir, mut store, space) = store("window");
    let first = store.allocate_session_id().unwrap();
    let far = first + SESSION_ID_RESERVE_WINDOW + 1;
    assert!(store.tab_create(&tab(space, far), true).is_err());
    assert!(store.tab_create(&tab(space, MAX_SESSION_ID), true).is_err());
    assert_eq!(store.allocate_session_id().unwrap(), first + 1);
}
