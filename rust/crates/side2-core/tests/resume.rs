use side2_core::{collect_reboot_recovery_candidates, WorkspaceStore};
use side2_proto::{
    KeepSpec, PaneKind, SessionId, SpaceCreate, SpaceId, SplitNode, TabCreate, TabId,
    TerminalSessionRegister,
};
use std::collections::BTreeSet;
use std::fs;
use std::os::unix::fs::DirBuilderExt;
use std::path::PathBuf;

const ID: &str = "01a295ff-0000-7000-8000-00000000000a";
const OTHER: &str = "01a295ff-0000-7000-8000-00000000000b";

struct Fixture(PathBuf);

impl Fixture {
    fn new(name: &str) -> (Self, WorkspaceStore) {
        let path = std::env::temp_dir().join(format!(
            "side2-resume-{}-{name}",
            side2_crypto::random_hex(6)
        ));
        // WorkspaceStore rejects existing state directories with group or
        // other permissions. Keep the fixture private even under umask 0022.
        fs::DirBuilder::new().mode(0o700).create(&path).unwrap();
        let dir = Self(path);
        let mut store = WorkspaceStore::open(&dir.0).unwrap();
        store
            .space_create(
                &SpaceCreate {
                    name: "work".into(),
                    cwd: "/tmp".into(),
                    ..Default::default()
                },
                true,
            )
            .unwrap();
        (dir, store)
    }
}

impl Drop for Fixture {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn node(sid: u64, harness: &str, id: &str) -> SplitNode {
    SplitNode {
        kind: PaneKind::Terminal,
        session_id: SessionId(sid),
        pane_name: format!("shell-{sid}"),
        keep: KeepSpec {
            enabled: true,
            harness: harness.into(),
            external_session_id: id.into(),
            cwd: "/tmp".into(),
            ..Default::default()
        },
        ..Default::default()
    }
}

fn tab(store: &mut WorkspaceStore, nodes: Vec<SplitNode>, pinned: bool, focus: bool) -> TabId {
    store
        .tab_create(
            &TabCreate {
                space_id: SpaceId(1),
                title: "tab".into(),
                nodes,
                pinned,
                ..Default::default()
            },
            focus,
        )
        .unwrap()
        .tab_id
}

fn reg() -> TerminalSessionRegister {
    TerminalSessionRegister {
        session_id: SessionId(42),
        harness: "agy".into(),
        external_session_id: ID.into(),
        cwd: "/tmp".into(),
    }
}

#[test]
fn follows_only_the_removed_tab_and_persists_once() {
    let (dir, mut store) = Fixture::new("follow");
    tab(&mut store, vec![node(14, "agy", ID)], false, true);
    tab(&mut store, vec![node(20, "", "")], false, false);
    let survivor = tab(&mut store, vec![node(42, "", "")], false, false);
    let rev = store.workspace().workspace_rev;
    assert!(store.handoff_terminal(SessionId(14), &reg()).unwrap());
    assert_eq!(store.workspace().workspace_rev, rev + 1);
    assert_eq!(store.workspace().spaces[0].active_tab_id, survivor);
    drop(store);
    let store = WorkspaceStore::open(&dir.0).unwrap();
    assert_eq!(
        store.referenced_sessions(),
        BTreeSet::from([SessionId(20), SessionId(42)])
    );
    assert_eq!(
        store.workspace().tabs[1].nodes[0].keep.external_session_id,
        ID
    );
    assert_eq!(store.workspace().spaces[0].active_tab_id, survivor);
}

#[test]
fn active_shell_tracks_a_sibling_or_keeps_unrelated_focus() {
    let (_dir, mut store) = Fixture::new("focus");
    tab(
        &mut store,
        vec![node(14, "agy", ID), node(15, "", ""), node(42, "", "")],
        false,
        true,
    );
    let unrelated = tab(&mut store, vec![node(7, "claude", OTHER)], false, true);
    assert!(store.handoff_terminal(SessionId(14), &reg()).unwrap());
    assert_eq!(store.workspace().spaces[0].active_tab_id, unrelated);
    let t = &store.workspace().tabs[0];
    assert_eq!(t.nodes[t.active_leaf as usize].session_id, SessionId(42));
    assert_eq!(t.nodes[0].session_id, SessionId(15));
}

#[test]
fn preserve_ambiguous_and_pinned_entries() {
    for (i, mut nodes) in [
        vec![node(14, "agy", ID), node(42, "", "")],
        vec![node(14, "agy", ID)],
        vec![node(14, "agy", ID), node(42, "agy", OTHER)],
        vec![node(14, "agy", OTHER), node(42, "", "")],
        vec![node(14, "agy", ID), node(42, "", ""), node(9, "agy", ID)],
        vec![node(14, "agy", ID), node(42, "", ""), node(42, "", "")],
        vec![node(14, "agy", ID), node(42, "claude", "")],
    ]
    .into_iter()
    .enumerate()
    {
        let (_dir, mut store) = Fixture::new(&format!("preserve{i}"));
        tab(&mut store, std::mem::take(&mut nodes), i == 0, true);
        let rev = store.workspace().workspace_rev;
        assert!(!store.handoff_terminal(SessionId(14), &reg()).unwrap());
        assert_eq!(store.workspace().workspace_rev, rev);
    }
}

#[test]
fn failed_persistence_leaves_the_old_terminal_owned() {
    let (dir, mut store) = Fixture::new("write");
    tab(
        &mut store,
        vec![node(14, "agy", ID), node(42, "", "")],
        false,
        true,
    );
    let path = dir.0.join("workspace");
    fs::remove_file(&path).unwrap();
    fs::create_dir(&path).unwrap();
    assert!(store.handoff_terminal(SessionId(14), &reg()).is_err());
    assert_eq!(
        store.workspace().tabs[0].nodes[0].keep.external_session_id,
        ID
    );
    assert!(store.workspace().tabs[0].nodes[1]
        .keep
        .external_session_id
        .is_empty());
}

#[test]
fn recover_one_of_each_conversation_and_keep_plain_shells() {
    let (_dir, mut store) = Fixture::new("recover");
    for harness in ["agy", "claude", "codex"] {
        let offset = store.workspace().tabs.len() as u64 * 10;
        tab(
            &mut store,
            vec![node(offset + 1, harness, ID)],
            false,
            false,
        );
        tab(
            &mut store,
            vec![node(offset + 2, harness, ID)],
            harness == "claude",
            true,
        );
    }
    tab(
        &mut store,
        vec![node(61, "agy", OTHER), node(62, "", ""), node(63, "", "")],
        false,
        false,
    );
    let live = BTreeSet::from([SessionId(2)]);
    let mut pending = collect_reboot_recovery_candidates(store.workspace(), &live, None);
    assert_eq!(
        store
            .consolidate_pending_resumes(&mut pending, &live)
            .unwrap(),
        3
    );
    let survivors: BTreeSet<_> = pending.iter().map(|p| p.session_id.0).collect();
    assert_eq!(survivors, BTreeSet::from([22, 42, 61, 62, 63]));
    assert!(store.referenced_sessions().contains(&SessionId(2)));
    let rev = store.workspace().workspace_rev;
    assert_eq!(
        store
            .consolidate_pending_resumes(&mut pending, &live)
            .unwrap(),
        0
    );
    assert_eq!(store.workspace().workspace_rev, rev);
}

#[test]
fn never_infer_shutdown_from_an_unreachable_holder_or_a_second_view() {
    let (_dir, mut store) = Fixture::new("orphan");
    tab(
        &mut store,
        vec![node(1, "codex", ID), node(2, "codex", ID)],
        false,
        true,
    );
    tab(
        &mut store,
        vec![
            node(3, "agy", OTHER),
            node(4, "agy", OTHER),
            node(4, "agy", OTHER),
        ],
        false,
        false,
    );
    let live = BTreeSet::new();
    let mut pending = collect_reboot_recovery_candidates(store.workspace(), &live, None);
    pending.retain(|r| r.session_id != SessionId(1));
    assert_eq!(
        store
            .consolidate_pending_resumes(&mut pending, &live)
            .unwrap(),
        0
    );
    assert_eq!(store.referenced_sessions().len(), 4);
}
