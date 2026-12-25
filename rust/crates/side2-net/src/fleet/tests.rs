use super::*;
use side2_proto::{AgentStatusListing, PromptV2Listing};
use std::os::unix::net::UnixStream;

#[test]
fn terminal_activity_cannot_answer_handshake_requests() {
    let ep = Epoll::new().unwrap();
    let (link, _other) = UnixStream::pair().unwrap();
    let mut mesh = FleetMesh::new();
    let mut peer = Peer::new(FleetPeerSpec {
        id: "peer".into(),
        ..Default::default()
    });
    peer.sock_fd = Some(link.into());
    peer.state = FleetPeerState::Connecting;
    peer.begin_handshake_step(HandshakePhase::WaitHelloV5);
    mesh.peers.insert("peer".into(), peer);

    let caps = WIRE_CAP_TRANSCRIPT_PUSH | WIRE_CAP_PROMPT_V2;
    let replies = [
        Message::Welcome(Welcome::default()),
        Message::ServerCapabilities(ServerCapabilities {
            capabilities: caps,
            ..Default::default()
        }),
        Message::WorkspaceState(WorkspaceState {
            workspace_rev: 7,
            ..Default::default()
        }),
        Message::AgentStatusListing(AgentStatusListing::default()),
        Message::PromptV2Listing(PromptV2Listing::default()),
    ];
    for (i, reply) in replies.into_iter().enumerate() {
        let request_id = RequestId(1 + i as u64);
        // A terminal can change at any time, even between Hello and the
        // capabilities reply. A stale reply is not the current one either.
        let phase = mesh.peers["peer"].phase;
        let event = TerminalStatusUpdate {
            session_id: SessionId(41 + i as u64),
            alive: true,
            ..Default::default()
        };
        for (id, message) in [
            (RequestId(0), Message::TerminalStatusUpdate(event)),
            (RequestId(999), Message::Ack(Ack {})),
        ] {
            mesh.handle_peer_packet(
                &ep,
                "peer",
                Packet {
                    request_id: id,
                    message,
                },
            );
            assert_eq!(mesh.peers["peer"].phase, phase);
            assert!(mesh.peers["peer"].pending.contains_key(&request_id));
            assert!(!mesh.peer_connected("peer"));
            assert!(mesh.take_actions().is_empty());
        }
        mesh.handle_peer_packet(
            &ep,
            "peer",
            Packet {
                request_id,
                message: reply,
            },
        );
    }
    assert!(mesh.peer_connected("peer"));
    assert!(mesh.peers["peer"].pending.is_empty());
    assert_eq!(mesh.peer_capabilities("peer"), caps);
    let info = mesh.peer_info("peer").unwrap();
    assert_eq!(info.workspace.workspace_rev, 7);
    assert!(info.terminals.iter().any(|t| t.session_id == SessionId(42)));
    assert!(matches!(
        mesh.take_actions().as_slice(),
        [FleetAction::PeerUpdated(_)]
    ));
}

#[test]
fn unrelated_pushes_cannot_extend_a_stalled_handshake() {
    let ep = Epoll::new().unwrap();
    let mut mesh = FleetMesh::new();
    mesh.started = true;
    let mut peer = Peer::new(FleetPeerSpec {
        id: "peer".into(),
        auto_connect: true,
        ..Default::default()
    });
    peer.state = FleetPeerState::Connecting;
    let req = peer.begin_handshake_step(HandshakePhase::WaitWorkspace);
    let PendingRoute::Handshake { deadline_ms } = peer.pending[&req] else {
        panic!("missing handshake request");
    };
    mesh.peers.insert("peer".into(), peer);
    assert_eq!(mesh.next_timeout_ms(deadline_ms - 10), Some(10));
    mesh.tick(&ep, deadline_ms - 1);
    mesh.handle_peer_packet(
        &ep,
        "peer",
        Packet {
            request_id: RequestId(0),
            message: Message::TerminalStatusUpdate(TerminalStatusUpdate::default()),
        },
    );
    assert_eq!(mesh.next_timeout_ms(deadline_ms), Some(0));
    mesh.tick(&ep, deadline_ms);
    let p = &mesh.peers["peer"];
    assert_eq!(p.state, FleetPeerState::Reconnecting);
    assert_eq!(p.error, "fleet handshake timeout");
    assert!(p.pending.is_empty());
}
