//! Observable agent.v1 behavior carried over from the C++ directory tests.
//! No real agent, terminal, workspace or credential is used here.
use serde_json::Value;
use side2_core::{
    authorize_message, authorize_ws_v2_method, format_scopes, parse_scopes, AgentActor,
    AgentDirectory, CallerContext, OpKind, Scope,
};
use side2_proto::{
    AgentState, AgentStatusUpdate, Message, PromptOpened, PromptResult, SessionId, SpaceId,
    SpaceState, SplitNode, TabId, TabState, TerminalLifecycleEvent, TerminalLifecycleKind,
    WorkspaceState,
};

fn actor() -> AgentActor {
    AgentActor {
        grants: CallerContext {
            scopes: Scope::AGENT_OBSERVE,
            allowed_space_ids: vec![1],
            ..Default::default()
        },
        subject: "observer".into(),
    }
}

fn fixture() -> WorkspaceState {
    let mut ws = WorkspaceState {
        active_space_id: SpaceId(1),
        ..Default::default()
    };
    for i in 1..=2 {
        let tab_id = TabId(i + 2);
        ws.spaces.push(SpaceState {
            space_id: SpaceId(i),
            name: format!("space-{i}"),
            cwd: "PRIVATE working directory".into(),
            active_tab_id: tab_id,
            tab_order: vec![tab_id],
            ..Default::default()
        });
        ws.tabs.push(TabState {
            tab_id,
            space_id: SpaceId(i),
            title: format!("tab-{i}"),
            meta_json: "PRIVATE metadata".into(),
            nodes: vec![SplitNode {
                session_id: SessionId(i + 6),
                pane_name: format!("agent-{i}"),
                ..Default::default()
            }],
            ..Default::default()
        });
    }
    ws
}

fn signal(id: u64, state: AgentState) -> AgentStatusUpdate {
    AgentStatusUpdate {
        session_id: SessionId(id),
        state,
        source: "hook".into(),
        detail: "PRIVATE report".into(),
        harness: "codex".into(),
        external_session_id: format!("PRIVATE thread-{id}"),
        ..Default::default()
    }
}

fn cursor(v: &Value) -> u64 {
    v["cursor"].as_str().unwrap().parse().unwrap()
}

#[test]
fn metadata_is_read_only_for_both_transports() {
    let mut ctx = CallerContext::local_peer();
    for scope in [Scope::TERM_META, Scope::TERM_READ] {
        ctx.scopes = scope | Scope::FLEET_ROUTE;
        for msg in [
            Message::TerminalList(Default::default()),
            Message::AgentStatusList(Default::default()),
        ] {
            assert_eq!(authorize_message(&ctx, &msg).unwrap().kind, OpKind::Read);
        }
        for msg in [
            Message::TerminalClearFlags(Default::default()),
            Message::AgentReport(Default::default()),
        ] {
            assert!(authorize_message(&ctx, &msg).is_err());
        }
        for remote in [false, true] {
            assert!(authorize_ws_v2_method(&ctx, "terminal.list", remote).is_ok());
            assert!(authorize_ws_v2_method(&ctx, "terminal.clear_flags", remote).is_err());
        }
    }
    ctx.scopes = Scope::TERM_WRITE;
    assert!(authorize_ws_v2_method(&ctx, "terminal.clear_flags", false).is_ok());
    assert!(authorize_message(&ctx, &Message::AgentReport(Default::default())).is_ok());
}

#[test]
fn observing_and_messaging_have_independent_grants() {
    let mut ctx = CallerContext {
        scopes: parse_scopes("agent:observe"),
        ..Default::default()
    };
    for method in ["agent.snapshot", "agent.watch"] {
        assert_eq!(
            authorize_ws_v2_method(&ctx, method, false).unwrap().kind,
            OpKind::Read
        );
        assert!(authorize_ws_v2_method(&ctx, method, true).is_err());
    }
    for method in ["agent.launch", "agent.message", "agent.request.get"] {
        assert!(authorize_ws_v2_method(&ctx, method, false).is_err());
    }
    ctx.scopes = Scope::AGENT_SCOPES | Scope::FLEET_ROUTE;
    assert_eq!(parse_scopes(&format_scopes(ctx.scopes)), ctx.scopes);
    assert!(authorize_ws_v2_method(&ctx, "agent.message", true).is_ok());
    ctx.allowed_session_ids.push(7);
    assert!(authorize_ws_v2_method(&ctx, "agent.message", true).is_err());
    ctx.allowed_hosts.push("peer".into());
    assert!(authorize_ws_v2_method(&ctx, "agent.message", true).is_ok());
    for scope in [Scope::AGENT_OWNED, Scope::AGENT_GRANTED] {
        ctx.scopes = scope;
        assert_eq!(
            authorize_ws_v2_method(&ctx, "agent.message", false)
                .unwrap()
                .required_scopes,
            scope
        );
        assert!(authorize_ws_v2_method(&ctx, "agent.launch", false).is_err());
    }
}

#[test]
fn pending_questions_preserve_rounds_and_hide_contents() {
    let mut dir = AgentDirectory::new(123);
    let mut a = actor();
    a.grants.scopes |= Scope::AGENT_GRANTED;
    a.grants.allowed_session_ids.push(7);
    dir.workspace(&fixture());
    dir.status(&signal(7, AgentState::Working), false, "", "");
    dir.status(&signal(8, AgentState::Idle), true, "", "");
    dir.event(&Message::PromptOpened(PromptOpened {
        session_id: SessionId(7),
        prompt_id: 44,
        prompt_epoch: 1,
        question: "PRIVATE question".into(),
        options: vec!["PRIVATE option".into()],
        ..Default::default()
    }));
    let snap = dir.snapshot(&a);
    assert_eq!(snap["sessions"].as_array().unwrap().len(), 1);
    assert_eq!(snap["tabs"][0]["active_session_id"], "7");
    assert_eq!(snap["sessions"][0]["needs_input"], true);
    assert_eq!(snap["sessions"][0]["can_message"], false);
    assert!(!snap.to_string().contains("PRIVATE"));
    assert!(!snap.to_string().contains("agent-2"));
    for epoch in [2, 1] {
        dir.event(&Message::PromptResult(PromptResult {
            prompt_id: 44,
            prompt_epoch: epoch,
            status: "answered".into(),
            ..Default::default()
        }));
        assert_eq!(dir.find(7).unwrap().prompt, epoch == 2);
    }
    for state in [
        AgentState::Blocked,
        AgentState::Unknown,
        AgentState::Working,
    ] {
        dir.status(&signal(7, state), false, "", "");
    }
    dir.status(&signal(7, AgentState::Working), false, "PRIVATE turn", "");
    let mut idle = signal(7, AgentState::Idle);
    dir.status(&idle, true, "", "");
    dir.status(&idle, true, "wrong turn", "completed");
    assert!(dir.find(7).unwrap().outcome.is_empty());
    dir.status(&idle, true, "PRIVATE turn", "failed");
    dir.status(&signal(7, AgentState::Working), false, "", "");
    let page = dir.watch(&a, 123, cursor(&snap));
    assert_eq!(page, dir.watch(&a, 123, cursor(&snap)));
    assert!(!page.to_string().contains("PRIVATE"));
    let events = page["events"].as_array().unwrap();
    assert_eq!(events.len(), 8);
    assert_eq!(
        events[6]["session"]["round_id"],
        snap["sessions"][0]["round_id"]
    );
    assert_eq!(events[6]["session"]["outcome"], "failed");
    assert_ne!(
        events[7]["session"]["round_id"],
        snap["sessions"][0]["round_id"]
    );
    assert!(events[7]["session"]["outcome"].is_null());
    idle.source = "hook+question".into();
    dir.status(&idle, true, "", "");
    assert!(!dir.find(7).unwrap().can_message(&a));
    idle.source = "hook".into();
    dir.status(&idle, true, "", "");
    assert!(dir.find(7).unwrap().can_message(&a));
}

#[test]
fn movement_preserves_the_last_visible_location_and_replacement_changes_the_reference() {
    let mut dir = AgentDirectory::new(123);
    let mut a = actor();
    let mut ws = fixture();
    dir.workspace(&ws);
    dir.status(&signal(7, AgentState::Idle), true, "", "");
    dir.status(&signal(8, AgentState::Working), false, "", "");
    let start = cursor(&dir.snapshot(&a));
    let (left, right) = ws.tabs.split_at_mut(1);
    std::mem::swap(&mut left[0].nodes, &mut right[0].nodes);
    dir.workspace(&ws);
    let moved = dir.watch(&a, 123, start);
    assert_eq!(moved["events"].as_array().unwrap().len(), 3);
    assert_eq!(moved["events"][1]["kind"], "detached");
    assert_eq!(moved["events"][1]["session"]["name"], "agent-1");
    assert_eq!(moved["events"][2]["session"]["session_id"], "8");
    a.grants.allowed_session_ids.push(7);
    let hidden = dir.snapshot(&a);
    for key in ["sessions", "tabs", "spaces"] {
        assert!(hidden[key].as_array().unwrap().is_empty());
    }
    assert!(hidden["active_space_id"].is_null());
    a.grants.allowed_space_ids.clear();
    assert_eq!(dir.snapshot(&a)["tabs"].as_array().unwrap().len(), 1);
    let previous = dir.find(7).unwrap().session_ref.clone();
    let mut replacement = signal(7, AgentState::Idle);
    replacement.external_session_id = "other".into();
    dir.status(&replacement, true, "", "");
    assert_ne!(dir.find(7).unwrap().session_ref, previous);
    for kind in [
        TerminalLifecycleKind::Exited,
        TerminalLifecycleKind::Removed,
    ] {
        dir.event(&Message::TerminalLifecycleEvent(TerminalLifecycleEvent {
            session_id: SessionId(7),
            kind,
            exit_status: 3,
            ..Default::default()
        }));
        if kind == TerminalLifecycleKind::Exited {
            assert_eq!(dir.find(7).unwrap().exit_status, Some(3));
            assert!(!dir.find(7).unwrap().alive);
        }
    }
    assert!(dir.find(7).is_none());
}

#[test]
fn watches_reset_for_missing_history_and_page_without_skipping_events() {
    let mut dir = AgentDirectory::new(123);
    dir.workspace(&fixture());
    let a = actor();
    for i in 0..AgentDirectory::CAPACITY + 8 {
        let state = if i % 2 == 0 {
            AgentState::Idle
        } else {
            AgentState::Working
        };
        dir.status(&signal(7, state), false, "", "");
    }
    let last = cursor(&dir.snapshot(&a));
    let start = last - AgentDirectory::CAPACITY as u64;
    for (epoch, after) in [(122, last), (123, u64::MAX), (123, start - 1)] {
        assert_eq!(dir.watch(&a, epoch, after)["reset"], true);
    }
    let mut after = start;
    while after < last {
        let page = dir.watch(&a, 123, after);
        assert_eq!(page["reset"], false);
        let events = page["events"].as_array().unwrap();
        assert_eq!(events.len(), 128);
        assert_eq!(cursor(&page), cursor(events.last().unwrap()));
        assert_eq!(cursor(&page), after + 128);
        after = cursor(&page);
        assert_eq!(page["more"], after < last);
    }
    assert!(dir.watch(&a, 123, last)["events"]
        .as_array()
        .unwrap()
        .is_empty());
}
