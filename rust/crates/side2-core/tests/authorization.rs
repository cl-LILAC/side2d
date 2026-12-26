//! Scope rules and the token store decide what a remote caller may do.

use std::fs;
use std::os::unix::fs::DirBuilderExt;
use std::path::PathBuf;

use side2_core::{
    allows_host, allows_session, allows_space, authorize_message, authorize_ws_v2_method,
    classify_ws_v2_method, effective_scopes, enforce_resource, format_scopes, has_scopes,
    parse_scopes, AuthStore, CallerContext, Scope, TokenIssueRequest,
};
use side2_proto::Message;

fn caller(scopes: u64) -> CallerContext {
    CallerContext {
        principal: "token:test".into(),
        auth_kind: "bearer-token".into(),
        scopes,
        ..CallerContext::default()
    }
}

#[test]
fn the_default_caller_may_do_nothing() {
    let nobody = CallerContext::default();
    assert_eq!(nobody.scopes, Scope::NONE);
    assert_ne!(nobody.auth_kind, "uds_peercred");
    for method in [
        "terminal.input",
        "terminal.attach",
        "workspace.get",
        "tab.add_shell",
        "token.issue",
        "mesh.invite",
    ] {
        let spec = classify_ws_v2_method(method).unwrap_or_else(|| panic!("{method} unknown"));
        assert_ne!(spec.required_scopes, Scope::NONE, "{method} needs no scope");
        assert!(authorize_ws_v2_method(&nobody, method, false).is_err(), "{method}");
        assert!(authorize_ws_v2_method(&CallerContext::local_peer(), method, false).is_ok());
    }
    assert!(authorize_message(&nobody, &Message::WorkspaceGet(Default::default())).is_err());
    assert!(authorize_message(
        &CallerContext::local_peer(),
        &Message::WorkspaceGet(Default::default())
    )
    .is_ok());
}

#[test]
fn scope_names_round_trip_and_unknown_names_grant_nothing() {
    for bit in 0..25u32 {
        let scope = 1u64 << bit;
        let name = format_scopes(scope);
        assert_ne!(name, "none", "bit {bit} has no name");
        assert_eq!(parse_scopes(&name), scope, "{name}");
    }
    assert_eq!(parse_scopes("term:read, workspace:read"), Scope::TERM_READ | Scope::WORKSPACE_READ);
    assert_eq!(parse_scopes("TERM:READ"), Scope::TERM_READ);
    assert_eq!(parse_scopes("*"), Scope::ALL);
    assert_eq!(parse_scopes(""), Scope::NONE);
    assert_eq!(parse_scopes("none"), Scope::NONE);
    // A misspelt scope must not widen what is granted.
    assert_eq!(parse_scopes("term:reed,admin:everything,root"), Scope::NONE);
    assert_eq!(parse_scopes("term:read,bogus"), Scope::TERM_READ);
    assert_eq!(format_scopes(Scope::ALL), "*");
}

#[test]
fn a_scope_implies_only_its_weaker_forms() {
    assert!(has_scopes(&caller(Scope::TERM_READ), Scope::TERM_META));
    assert!(!has_scopes(&caller(Scope::TERM_META), Scope::TERM_READ));
    assert!(!has_scopes(&caller(Scope::TERM_READ), Scope::TERM_WRITE));
    assert!(has_scopes(&caller(Scope::WORKSPACE_WRITE), Scope::WORKSPACE_READ));
    assert!(!has_scopes(&caller(Scope::WORKSPACE_READ), Scope::WORKSPACE_WRITE));
    assert!(has_scopes(&caller(Scope::CONFIG_WRITE), Scope::CONFIG_READ));
    assert!(has_scopes(&caller(Scope::ADMIN), Scope::ADMIN_TOKENS | Scope::ADMIN_MESH));
    assert!(!has_scopes(&caller(Scope::ADMIN_MESH), Scope::ADMIN_TOKENS));
    // Admin is not a wildcard over terminals.
    assert!(!has_scopes(&caller(Scope::ADMIN), Scope::TERM_WRITE));
    // Every scope asked for is needed, not any one of them.
    assert!(!has_scopes(&caller(Scope::TERM_READ), Scope::TERM_READ | Scope::FLEET_ROUTE));
    assert_eq!(effective_scopes(Scope::NONE), Scope::NONE);
}

#[test]
fn resource_limits_narrow_a_token() {
    let mut ctx = caller(Scope::TERM_WRITE);
    assert!(allows_host(&ctx, "any") && allows_space(&ctx, 9) && allows_session(&ctx, 5, None));

    ctx.allowed_hosts = vec!["alpha".into()];
    assert!(allows_host(&ctx, "alpha"));
    assert!(!allows_host(&ctx, "beta"));
    assert!(!allows_host(&ctx, ""), "an unnamed host is not a permitted host");

    ctx.allowed_space_ids = vec![3];
    assert!(allows_space(&ctx, 3) && !allows_space(&ctx, 4));
    assert!(allows_session(&ctx, 50, Some(3)));
    assert!(!allows_session(&ctx, 50, Some(4)));
    assert!(!allows_session(&ctx, 50, None), "a session in no known space is refused");

    ctx.allowed_session_ids = vec![50];
    assert!(allows_session(&ctx, 50, Some(3)));
    assert!(!allows_session(&ctx, 51, Some(3)), "both limits apply together");

    assert!(enforce_resource(&ctx, "alpha", Some(3), Some(50)).is_ok());
    for (host, space, session) in [
        ("beta", Some(3), Some(50)),
        ("alpha", Some(4), Some(50)),
        ("alpha", Some(3), Some(51)),
        ("alpha", None, Some(50)),
    ] {
        let err = enforce_resource(&ctx, host, space, session).unwrap_err();
        assert!(err.message.starts_with("permission_denied"), "{}", err.message);
    }
}

#[test]
fn a_legacy_token_cannot_use_the_v2_protocol() {
    let mut ctx = caller(Scope::ALL);
    assert!(authorize_ws_v2_method(&ctx, "workspace.get", false).is_ok());
    ctx.v1_only = true;
    assert!(authorize_ws_v2_method(&ctx, "workspace.get", false).is_err());
}

struct Dir(PathBuf);

impl Drop for Dir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn dir(name: &str) -> Dir {
    let path = std::env::temp_dir().join(format!(
        "side2-auth-{}-{name}",
        side2_crypto::random_hex(6)
    ));
    fs::DirBuilder::new().mode(0o700).create(&path).unwrap();
    Dir(path)
}

#[test]
fn a_token_lives_until_it_expires_or_is_revoked() {
    let d = dir("tokens");
    let mut store = AuthStore::open(&d.0).unwrap();
    let issued = store
        .issue_token(
            &TokenIssueRequest {
                label: "phone".into(),
                scopes: Scope::TERM_READ,
                allowed_hosts: vec!["alpha".into()],
                allowed_session_ids: vec![7],
                ttl_ms: 1_000,
                ..Default::default()
            },
            10_000,
        )
        .unwrap();

    let ctx = store.verify_token(&issued.secret, 10_500, true).unwrap();
    assert_eq!(ctx.scopes, Scope::TERM_READ);
    assert_eq!(ctx.allowed_hosts, ["alpha"]);
    assert_eq!(ctx.allowed_session_ids, [7]);
    assert_eq!(ctx.token_id, issued.record.token_id);
    assert_eq!(ctx.auth_kind, "bearer-token");

    // Not the secret, part of it, or it with something added.
    assert!(store.verify_token("", 10_500, true).is_none());
    assert!(store.verify_token(&issued.secret[..issued.secret.len() - 1], 10_500, true).is_none());
    assert!(store.verify_token(&format!("{}0", issued.secret), 10_500, true).is_none());
    assert!(store.verify_token(&issued.record.token_id, 10_500, true).is_none());

    // The secret is not what is stored.
    let on_disk = fs::read_to_string(store.path()).unwrap();
    assert!(!on_disk.contains(&issued.secret));

    // At its expiry it is over.
    assert!(store.verify_token(&issued.secret, 10_999, true).is_some());
    assert!(store.verify_token(&issued.secret, 11_000, true).is_none());
    assert!(!store.is_token_active(&issued.record.token_id, 11_000));

    let lasting = store
        .issue_token(
            &TokenIssueRequest {
                label: "desk".into(),
                scopes: Scope::WORKSPACE_READ,
                ..Default::default()
            },
            20_000,
        )
        .unwrap();
    assert!(store.verify_token(&lasting.secret, u64::MAX / 2, true).is_some());
    assert!(store.revoke_token(&lasting.record.token_id, 30_000).unwrap());
    assert!(store.verify_token(&lasting.secret, 30_001, true).is_none());
    assert!(!store.revoke_token("no-such-token", 30_000).unwrap());
    drop(store);

    // Revocation survives a restart.
    let mut reopened = AuthStore::open(&d.0).unwrap();
    assert!(reopened.verify_token(&lasting.secret, 30_002, true).is_none());
    assert_eq!(reopened.list_tokens().len(), 2);
}

#[test]
fn a_legacy_token_is_refused_where_v2_is_required() {
    let d = dir("legacy");
    let mut store = AuthStore::open(&d.0).unwrap();
    let issued = store
        .issue_token(
            &TokenIssueRequest {
                label: "old-phone".into(),
                scopes: Scope::TERM_READ,
                v1_only: true,
                ..Default::default()
            },
            1,
        )
        .unwrap();
    assert!(store.verify_token(&issued.secret, 2, true).is_none());
    let ctx = store.verify_token(&issued.secret, 2, false).unwrap();
    assert!(ctx.v1_only);
}
