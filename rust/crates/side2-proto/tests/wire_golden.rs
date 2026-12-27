//! Keep all 149 original C++ opcodes and 28 byte vectors frozen. Check new
//! extensions separately, along with Prompt V2 conversions and negative cases.

use side2_proto::*;

fn from_hex(s: &str) -> Vec<u8> {
    let clean: String = s.chars().filter(|c| !c.is_whitespace()).collect();
    assert_eq!(clean.len() % 2, 0);
    (0..clean.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&clean[i..i + 2], 16).unwrap())
        .collect()
}

fn verify_golden(name: &str, expected_op: u16, req_id: u64, msg: Message, expected_hex: &str) {
    assert_eq!(msg.opcode(), expected_op, "{name}: opcode mismatch");
    let pkt = Packet {
        request_id: RequestId(req_id),
        message: msg,
    };
    let encoded = encode(&pkt).expect(name);
    assert!(encoded.len() >= 14, "{name}: encoded too short");
    let plen = payload_size(&encoded[..4]).expect(name);
    assert_eq!(plen as usize, encoded.len() - 4, "{name}: length mismatch");

    let golden = from_hex(expected_hex);
    assert_eq!(
        encoded, golden,
        "{name}: wire byte mismatch!\n  expected: {}\n  actual:   {}",
        golden.iter().map(|b| format!("{b:02x}")).collect::<String>(),
        encoded.iter().map(|b| format!("{b:02x}")).collect::<String>(),
    );

    let decoded = decode(&golden[4..]).expect(name);
    assert_eq!(decoded, pkt, "{name}: decoded packet mismatch");
    assert_eq!(encode(&decoded).expect(name), golden, "{name}: re-encode mismatch");
}

#[test]
fn s2f2_text_and_space_runs_with_stream_id() {
    let cells = ["a", "λ", "e\u{301}", " ", "", "β", "⚡"]
        .into_iter()
        .enumerate()
        .map(|(i, text)| Cell {
            grapheme: text.chars().map(u32::from).collect(),
            attrs: if i >= 5 { ATTR_BOLD } else { 0 },
            ..Default::default()
        })
        .collect();
    let frame = TerminalFrame {
        session_id: SessionId(1),
        generation: Generation(2),
        is_full_snapshot: true,
        cols: 7,
        rows: 1,
        changed: vec![Row { y: 0, cells }],
        ..Default::default()
    };
    let expected = from_hex(
        "53324632 0900 0700 0100 0000 0000 0100
         0100000000000000 0200000000000000
         0000 0300
         00000000 00000000 00000000 0300 0600 61cebb65cc81
         00000000 00000000 00000000 0200 0000
         00000000 00000000 01000000 0200 0500 ceb2e29aa1
         0300000000000000",
    );
    assert_eq!(encode_stream_s2f2_frame(&frame, 3), expected);
}

#[test]
fn frozen_ordinals_and_caps() {
    assert_eq!(Message::VARIANT_COUNT, 150);
    assert_eq!(WIRE_CAP_TRANSCRIPT_BLOCKS, 1 << 17);
    assert_eq!(WIRE_CAP_AGENT_EXEC_SHELL_SUBMIT, 1 << 18);
    let all_caps = [
        WIRE_CAP_COMPACT_FRAMES,
        WIRE_CAP_EVENT_REPLAY,
        WIRE_CAP_TRANSCRIPT_PUSH,
        WIRE_CAP_FLEET_MESH,
        WIRE_CAP_HEARTBEAT,
        WIRE_CAP_IMAGE_FETCH,
        WIRE_CAP_TERMINAL_RENAME,
        WIRE_CAP_LIFECYCLE_EVENTS,
        WIRE_CAP_TAB_UPDATE_IF_REVISION,
        WIRE_CAP_TERMINAL_SEND_SIGNAL,
        WIRE_CAP_WORKSPACE_EDITS,
        WIRE_CAP_IMAGE_UPLOAD,
        WIRE_CAP_AGENT_V1,
        WIRE_CAP_AGENT_SUBMIT,
        WIRE_CAP_AGENT_PROMPT_V2,
        WIRE_CAP_PROMPT_V2,
        WIRE_CAP_MCP_WORKSPACE,
        WIRE_CAP_TRANSCRIPT_BLOCKS,
        WIRE_CAP_AGENT_EXEC_SHELL_SUBMIT,
    ];
    let mut seen_bits = 0u64;
    for cap in all_caps {
        assert_eq!(cap.count_ones(), 1, "capability must be a single bit: {cap:#x}");
        assert_eq!(seen_bits & cap, 0, "duplicate capability bit: {cap:#x}");
        seen_bits |= cap;
    }
    assert_eq!(Message::TranscriptBlock(Default::default()).opcode(), 149);
    assert_eq!(PROTOCOL_VERSION, 1);
    assert_eq!(WIRE_CAP_PROMPT_V2, 1 << 15);
    assert_eq!(Message::Hello(Default::default()).opcode(), 0);
    assert_eq!(Message::WorkspaceState(Default::default()).opcode(), 74);
    assert_eq!(Message::CompactTerminalFrame(Default::default()).opcode(), 115);
    assert_eq!(Message::TerminalLifecycleEvent(Default::default()).opcode(), 131);
    assert_eq!(Message::AuthenticateToken(Default::default()).opcode(), 132);
    assert_eq!(Message::ImageUpload(Default::default()).opcode(), 138);
    assert_eq!(Message::AgentSubmit(Default::default()).opcode(), 143);
    assert_eq!(Message::PromptV2Opened(Default::default()).opcode(), 144);
    assert_eq!(Message::PromptV2Result(Default::default()).opcode(), 148);
}

#[test]
fn all_golden_vectors_match_cpp_byte_for_byte() {
    let def_col = Color { tag: ColorTag::Default, index: 0, r: 0, g: 0, b: 0 };
    let pal_col = Color { tag: ColorTag::Palette, index: 196, r: 0, g: 0, b: 0 };
    let rgb_col = Color { tag: ColorTag::Rgb, index: 0, r: 0x12, g: 0x34, b: 0x56 };

    let sample_keep = KeepSpec {
        enabled: true,
        template_name: "claude".into(),
        cwd: "/work/side2".into(),
        argv: vec!["claude".into()],
        harness: "claude".into(),
        external_session_id: "ext-1".into(),
    };
    let sample_node = SplitNode {
        is_split: false,
        vertical: false,
        ratio_milli: 500,
        first: 0,
        second: 0,
        kind: PaneKind::Terminal,
        session_id: SessionId(42),
        buffer_id: BufferId(0),
        pane_name: String::new(),
        keep: sample_keep.clone(),
    };

    verify_golden(
        "Hello", 0, 1,
        Message::Hello(Hello { version: 7, client_name: "golden-client".into() }),
        "0000001d 0000 0000000000000001 0007 0000000d 676f6c64656e2d636c69656e74",
    );

    verify_golden(
        "Welcome", 1, 1,
        Message::Welcome(Welcome {
            daemon_id: DaemonId(0x1122_3344_5566_7788),
            version: 7,
            terminals: vec![TerminalSummary {
                session_id: SessionId(42),
                cols: 80,
                rows: 24,
                alive: true,
                exit_status: -1,
                generation: Generation(3),
            }],
            buffers: vec![BufferSummary {
                buffer_id: BufferId(7),
                path: "/work/main.cpp".into(),
                buffer_rev: BufferRev(5),
                dirty: true,
            }],
            layout: LayoutSnapshot { layout_rev: 2, blob: "{}".into() },
        }),
        "00000066 0001 0000000000000001 \
         1122334455667788 0007 \
         00000001 000000000000002a 0050 0018 01 ffffffff 0000000000000003 \
         00000001 0000000000000007 0000000e 2f776f726b2f6d61696e2e637070 \
         0000000000000005 01 \
         0000000000000002 00000002 7b7d",
    );

    verify_golden(
        "TerminalCreate", 2, 2,
        Message::TerminalCreate(TerminalCreate {
            cols: 120,
            rows: 40,
            cwd: "/work/repo".into(),
            argv: vec!["bash".into(), "-l".into()],
        }),
        "0000002e 0002 0000000000000002 0078 0028 \
         0000000a 2f776f726b2f7265706f \
         00000002 00000004 62617368 00000002 2d6c",
    );

    verify_golden(
        "TerminalInputBytes", 8, 3,
        Message::TerminalInputBytes(TerminalInputBytes {
            session_id: SessionId(42),
            bytes: "echo hi\n".into(),
        }),
        "0000001e 0008 0000000000000003 000000000000002a 00000008 6563686f2068690a",
    );

    verify_golden(
        "TerminalKeyEvent", 9, 4,
        Message::TerminalKeyEvent(TerminalKeyEvent {
            session_id: SessionId(42),
            key: 0x0d,
            action: 1,
            mods: 4,
            utf8: "\r".into(),
        }),
        "0000001e 0009 0000000000000004 000000000000002a 0000000d 01 0004 00000001 0d",
    );

    verify_golden(
        "TerminalResize", 10, 5,
        Message::TerminalResize(TerminalResize {
            session_id: SessionId(42),
            cols: 132,
            rows: 50,
            cell_w_px: 9,
            cell_h_px: 18,
        }),
        "0000001a 000a 0000000000000005 000000000000002a 0084 0032 0009 0012",
    );

    verify_golden(
        "TerminalScrollbackRead", 11, 6,
        Message::TerminalScrollbackRead(TerminalScrollbackRead {
            session_id: SessionId(42),
            start_row: 100,
            max_rows: 25,
        }),
        "0000001a 000b 0000000000000006 000000000000002a 00000064 00000019",
    );

    verify_golden(
        "TerminalClose", 13, 7,
        Message::TerminalClose(TerminalClose { session_id: SessionId(42), signal: 15 }),
        "00000016 000d 0000000000000007 000000000000002a 0000000f",
    );

    let sample_frame = TerminalFrame {
        session_id: SessionId(42),
        generation: Generation(7),
        is_full_snapshot: true,
        cols: 80,
        rows: 24,
        active_screen: 0,
        cursor: Cursor { x: 5, y: 2, visible: true, style: 1 },
        changed: vec![Row {
            y: 0,
            cells: vec![
                Cell { grapheme: vec![0x41], fg: def_col, bg: def_col, attrs: 0, underline: 0, wide: 0 },
                Cell { grapheme: vec![0x0065, 0x0301], fg: pal_col, bg: rgb_col, attrs: ATTR_BOLD | ATTR_ITALIC, underline: 1, wide: 0 },
                Cell { grapheme: vec![], fg: def_col, bg: def_col, attrs: 0, underline: 0, wide: 0 },
            ],
        }],
    };
    verify_golden(
        "TerminalFrame", 14, 0,
        Message::TerminalFrame(sample_frame),
        "00000071 000e 0000000000000000 \
         000000000000002a 0000000000000007 01 0050 0018 00 0005 0002 01 01 \
         00000001 00000000 00000003 \
         00000001 00000041 0000000000 0000000000 00 00 00 \
         00000002 00000065 00000301 01c4000000 0200123456 03 01 00 \
         00000000 0000000000 0000000000 00 00 00",
    );

    verify_golden(
        "WorkspaceState", 74, 8,
        Message::WorkspaceState(WorkspaceState {
            workspace_rev: 9,
            active_space_id: SpaceId(1),
            spaces: vec![SpaceState {
                space_id: SpaceId(1),
                name: "Dev".into(),
                cwd: "/work/side2".into(),
                active_tab_id: TabId(10),
                tab_order: vec![TabId(10)],
                labels: vec![Label { key: "env".into(), value: "prod".into() }],
                meta_json: "{}".into(),
            }],
            tabs: vec![TabState {
                tab_id: TabId(10),
                space_id: SpaceId(1),
                title: "Claude".into(),
                pinned: true,
                active_leaf: 0,
                nodes: vec![sample_node.clone()],
                labels: vec![Label { key: "template".into(), value: "claude".into() }],
                meta_json: "{}".into(),
            }],
        }),
        "0000010e 004a 0000000000000008 \
         0000000000000009 0000000000000001 \
         00000001 0000000000000001 00000003 446576 0000000b 2f776f726b2f7369646532 \
         000000000000000a 00000001 000000000000000a \
         00000001 00000003 656e76 00000004 70726f64 00000002 7b7d \
         00000001 000000000000000a 0000000000000001 00000006 436c61756465 01 00000000 \
         00000001 00 00 000001f4 00000000 00000000 00 000000000000002a \
         0000000000000000 00000000 \
         01 00000006 636c61756465 0000000b 2f776f726b2f7369646532 \
         00000001 00000006 636c61756465 00000006 636c61756465 00000005 6578742d31 \
         00000001 00000008 74656d706c617465 00000006 636c61756465 00000002 7b7d",
    );

    verify_golden("WorkspaceGet", 75, 9, Message::WorkspaceGet(WorkspaceGet {}), "0000000a 004b 0000000000000009");

    verify_golden(
        "SpaceCreate", 77, 10,
        Message::SpaceCreate(SpaceCreate {
            name: "Dev".into(),
            cwd: "/work/side2".into(),
            labels: vec![Label { key: "env".into(), value: "prod".into() }],
            meta_json: "{}".into(),
        }),
        "00000039 004d 000000000000000a \
         00000003 446576 0000000b 2f776f726b2f7369646532 \
         00000001 00000003 656e76 00000004 70726f64 00000002 7b7d",
    );

    verify_golden(
        "SpaceUpdate", 78, 11,
        Message::SpaceUpdate(SpaceUpdate {
            space_id: SpaceId(1),
            name: "Dev2".into(),
            cwd: "/work/side2".into(),
            active_tab_id: TabId(10),
            labels: vec![Label { key: "k".into(), value: "v".into() }],
            meta_json: "{\"a\":1}".into(),
        }),
        "0000004a 004e 000000000000000b 0000000000000001 \
         00000004 44657632 0000000b 2f776f726b2f7369646532 000000000000000a \
         00000001 00000001 6b 00000001 76 00000007 7b2261223a317d",
    );

    verify_golden("SpaceDelete", 79, 12, Message::SpaceDelete(SpaceDelete { space_id: SpaceId(1) }), "00000012 004f 000000000000000c 0000000000000001");

    verify_golden(
        "TabCreate", 81, 13,
        Message::TabCreate(TabCreate {
            space_id: SpaceId(1),
            title: "Claude".into(),
            pinned: true,
            nodes: vec![sample_node.clone()],
            labels: vec![Label { key: "template".into(), value: "claude".into() }],
            meta_json: String::new(),
        }),
        "0000009d 0051 000000000000000d 0000000000000001 00000006 436c61756465 01 \
         00000001 00 00 000001f4 00000000 00000000 00 000000000000002a \
         0000000000000000 00000000 \
         01 00000006 636c61756465 0000000b 2f776f726b2f7369646532 \
         00000001 00000006 636c61756465 00000006 636c61756465 00000005 6578742d31 \
         00000001 00000008 74656d706c617465 00000006 636c61756465 00000000",
    );

    verify_golden(
        "TabUpdate", 82, 14,
        Message::TabUpdate(TabUpdate {
            tab_id: TabId(10),
            title: "Claude*".into(),
            pinned: false,
            active_leaf: 1,
            nodes: vec![sample_node],
            labels: vec![],
            meta_json: "{}".into(),
        }),
        "0000008e 0052 000000000000000e 000000000000000a 00000007 436c617564652a \
         00 00000001 \
         00000001 00 00 000001f4 00000000 00000000 00 000000000000002a \
         0000000000000000 00000000 \
         01 00000006 636c61756465 0000000b 2f776f726b2f7369646532 \
         00000001 00000006 636c61756465 00000006 636c61756465 00000005 6578742d31 \
         00000000 00000002 7b7d",
    );

    verify_golden("TabClose", 84, 15, Message::TabClose(TabClose { tab_id: TabId(10) }), "00000012 0054 000000000000000f 000000000000000a");
    verify_golden("TerminalClearFlags", 88, 16, Message::TerminalClearFlags(TerminalClearFlags { session_id: SessionId(42) }), "00000012 0058 0000000000000010 000000000000002a");
    verify_golden("TerminalPaste", 92, 17, Message::TerminalPaste(TerminalPaste { session_id: SessionId(42), utf8: "line1\nline2".into() }), "00000021 005c 0000000000000011 000000000000002a 0000000b 6c696e65310a6c696e6532");

    verify_golden(
        "ClientNegotiate", 112, 18,
        Message::ClientNegotiate(ClientNegotiate {
            capabilities: WIRE_CAP_COMPACT_FRAMES | WIRE_CAP_EVENT_REPLAY | WIRE_CAP_HEARTBEAT | WIRE_CAP_TERMINAL_RENAME,
            min_frame_interval_ms: 16,
            max_queued_bytes: 1_048_576,
            resume_event_seq: 99,
        }),
        "00000020 0070 0000000000000012 0000000000000053 0010 00100000 0000000000000063",
    );

    verify_golden(
        "ServerCapabilities", 113, 18,
        Message::ServerCapabilities(ServerCapabilities {
            capabilities: 0x7f,
            current_event_seq: 500,
            oldest_event_seq: 120,
            replay_gap: true,
        }),
        "00000023 0071 0000000000000012 000000000000007f 00000000000001f4 0000000000000078 01",
    );

    let compact_source = TerminalFrame {
        session_id: SessionId(42),
        generation: Generation(8),
        is_full_snapshot: false,
        cols: 80,
        rows: 24,
        active_screen: 1,
        cursor: Cursor { x: 3, y: 1, visible: false, style: 2 },
        changed: vec![Row {
            y: 1,
            cells: vec![
                Cell { grapheme: vec![], fg: def_col, bg: def_col, attrs: 0, underline: 0, wide: 0 },
                Cell { grapheme: vec![], fg: def_col, bg: def_col, attrs: 0, underline: 0, wide: 0 },
                Cell { grapheme: vec![0x20], fg: def_col, bg: def_col, attrs: 0, underline: 0, wide: 0 },
                Cell { grapheme: vec![0x20], fg: def_col, bg: def_col, attrs: 0, underline: 0, wide: 0 },
                Cell { grapheme: vec![0x20], fg: def_col, bg: def_col, attrs: 0, underline: 0, wide: 0 },
                Cell { grapheme: vec!['H' as u32], fg: def_col, bg: def_col, attrs: 0, underline: 0, wide: 0 },
                Cell { grapheme: vec!['i' as u32], fg: def_col, bg: def_col, attrs: 0, underline: 0, wide: 0 },
                Cell { grapheme: vec![0x0065, 0x0301], fg: pal_col, bg: rgb_col, attrs: ATTR_BOLD, underline: 0, wide: 0 },
                Cell { grapheme: vec![0x0065, 0x0301], fg: pal_col, bg: rgb_col, attrs: ATTR_BOLD, underline: 0, wide: 0 },
            ],
        }],
    };
    let compact = pack_frame(&compact_source).unwrap();
    verify_golden(
        "CompactTerminalFrame", 115, 0,
        Message::CompactTerminalFrame(compact.clone()),
        "00000079 0073 0000000000000000 \
         000000000000002a 0000000000000008 00 0050 0018 01 0003 0001 00 02 \
         00000002 \
         0000000000 0000000000 00 00 00 \
         01c4000000 0200123456 01 00 00 \
         00000001 00000001 00000004 \
         0000 00 0002 00000000 \
         0000 01 0003 00000000 \
         0000 02 0002 00000002 4869 \
         0001 03 0002 00000003 65cc81",
    );
    assert_eq!(unpack_frame(&compact).unwrap(), compact_source);

    verify_golden("Ping", 116, 19, Message::Ping(Ping { nonce: 0x0102_0304_0506_0708, sent_ms: 1_700_000_000_123 }), "0000001a 0074 0000000000000013 0102030405060708 0000018bcfe5687b");
    verify_golden("Pong", 117, 19, Message::Pong(Pong { nonce: 0x0102_0304_0506_0708, sent_ms: 1_700_000_000_123, server_ms: 1_700_000_000_128, event_seq: 501 }), "0000002a 0075 0000000000000013 0102030405060708 0000018bcfe5687b 0000018bcfe56880 00000000000001f5");
    verify_golden("TerminalRename", 130, 20, Message::TerminalRename(TerminalRename { session_id: SessionId(42), name: "build-watch".into() }), "00000021 0082 0000000000000014 000000000000002a 0000000b 6275696c642d7761746368");
    verify_golden("TerminalLifecycleEvent", 131, 21, Message::TerminalLifecycleEvent(TerminalLifecycleEvent { session_id: SessionId(42), kind: TerminalLifecycleKind::Removed, exit_status: -1, workspace_rev: 6, cause: "gone".into() }), "00000027 0083 0000000000000015 000000000000002a 03 ffffffff 0000000000000006 00000004 676f6e65");
    verify_golden("AuthenticateToken", 132, 22, Message::AuthenticateToken(AuthenticateToken { token: "test".into() }), "00000012 0084 0000000000000016 00000004 74657374");
    verify_golden("TabUpdateIfRevision", 133, 23, Message::TabUpdateIfRevision(TabUpdateIfRevision { workspace_rev: 0x1_0000_0002, update: TabUpdate { tab_id: TabId(10), title: "A".into(), pinned: true, active_leaf: 0, nodes: vec![], labels: vec![], meta_json: String::new() } }), "00000030 0085 0000000000000017 0000000100000002 000000000000000a 00000001 41 01 00000000 00000000 00000000 00000000");
    verify_golden("TerminalSendSignal", 134, 24, Message::TerminalSendSignal(TerminalSendSignal { session_id: SessionId(7), signal: 2 }), "00000016 0086 0000000000000018 0000000000000007 00000002");
    verify_golden("TabAddShellIfRevision", 135, 25, Message::TabAddShellIfRevision(TabAddShellIfRevision { workspace_rev: 12, tab_id: TabId(4), cols: 80, rows: 24, pane_name: "S".into(), keep: KeepSpec::default() }), "00000038 0087 0000000000000019 000000000000000c 0000000000000004 0050 0018 00000001 53 00 00000000 00000000 00000000 00000000 00000000");
    verify_golden("TabCloseIfRevision", 136, 26, Message::TabCloseIfRevision(TabCloseIfRevision { workspace_rev: 12, tab_id: TabId(4) }), "0000001a 0088 000000000000001a 000000000000000c 0000000000000004");
    verify_golden("SpaceUpdateIfRevision", 137, 27, Message::SpaceUpdateIfRevision(SpaceUpdateIfRevision { workspace_rev: 5, update: SpaceUpdate { space_id: SpaceId(6), name: "A".into(), cwd: String::new(), active_tab_id: TabId(0), labels: vec![], meta_json: String::new() } }), "00000033 0089 000000000000001b 0000000000000005 0000000000000006 00000001 41 00000000 0000000000000000 00000000 00000000");
    verify_golden("ImageUpload", 138, 28, Message::ImageUpload(ImageUpload { session_id: SessionId(7), png: WireBytes(vec![0x00, 0xff]) }), "00000018 008a 000000000000001c 0000000000000007 00000002 00ff");
    verify_golden("ImageUploaded", 139, 29, Message::ImageUploaded(ImageUploaded { session_id: SessionId(7), path: "/a".into(), size_bytes: 42 }), "0000001c 008b 000000000000001d 0000000000000007 00000002 2f61 0000002a");
}

#[test]
fn prompt_v2_roundtrip_and_v1_conversions() {
    let p2 = PromptV2Opened {
        daemon_id: DaemonId(42),
        session_id: SessionId(7),
        prompt_id: 99,
        prompt_epoch: 3,
        title: "Deploy plan".into(),
        questions: vec![
            PromptQuestionSpec {
                id: "env".into(),
                header: "Environment".into(),
                question: "Where should we deploy?".into(),
                options: vec![
                    PromptOptionSpec { label: "Staging".into(), description: "Safe sandbox".into(), recommended: true },
                    PromptOptionSpec { label: "Prod".into(), description: "Live traffic".into(), recommended: false },
                ],
                multi_select: false,
                allow_custom: true,
                custom_placeholder: "Or specify region...".into(),
            },
            PromptQuestionSpec {
                id: "checks".into(),
                header: "Checks".into(),
                question: "Which checks to run?".into(),
                options: vec![
                    PromptOptionSpec { label: "Unit".into(), description: String::new(), recommended: true },
                    PromptOptionSpec { label: "E2E".into(), description: "Full suite".into(), recommended: false },
                ],
                multi_select: true,
                allow_custom: false,
                custom_placeholder: String::new(),
            },
        ],
    };

    let wire = encode(&Packet { request_id: RequestId(30), message: Message::PromptV2Opened(p2.clone()) }).unwrap();
    assert_eq!(payload_size(&wire[..4]).unwrap() as usize, wire.len() - 4);
    let dec = decode(&wire[4..]).unwrap();
    assert_eq!(dec.request_id, RequestId(30));
    assert_eq!(dec.message, Message::PromptV2Opened(p2.clone()));

    let v1 = downgrade_prompt_v1(&p2);
    assert_eq!(v1.question, "Where should we deploy?");
    assert_eq!(v1.options, vec!["Staging", "Prod"]);
    let up = upgrade_prompt_v1(&v1);
    assert_eq!(up.questions.len(), 1);
    assert_eq!(up.questions[0].id, "q1");
    assert!(!up.questions[0].allow_custom);

    let up_cancel = upgrade_answer_v1(&PromptAnswer { prompt_id: 99, prompt_epoch: 3, request_id: "legacy-2".into(), option_index: -1 });
    assert!(up_cancel.cancel && up_cancel.answers.is_empty());
}

#[test]
fn negative_codec_checks() {
    let trailing = from_hex("004b 0000000000000009 ff");
    assert_eq!(decode(&trailing).unwrap_err().code, ErrorCode::Invalid);

    let bad_op = from_hex("ffff 0000000000000001");
    assert_eq!(decode(&bad_op).unwrap_err().code, ErrorCode::Invalid);

    let too_small = from_hex("00000009");
    assert_eq!(payload_size(&too_small).unwrap_err().code, ErrorCode::Limit);
}

#[test]
fn compact_frames_keep_every_style_and_cannot_expand_without_bound() {
    use side2_proto::{pack_frame, unpack_frame, CompactRow, CompactRun};

    // More distinct styles than cells that share one: every cell must come
    // back with its own colours.
    let cells: Vec<Cell> = (0..2000u32)
        .map(|i| Cell {
            grapheme: vec!['a' as u32 + (i % 26)],
            fg: Color { tag: ColorTag::Rgb, index: 0, r: (i % 251) as u8, g: (i % 7) as u8, b: (i / 251) as u8 },
            bg: Color { tag: ColorTag::Palette, index: (i % 200) as u8, r: 0, g: 0, b: 0 },
            attrs: (i % 3) as u8,
            underline: 0,
            wide: 0,
        })
        .collect();
    let frame = TerminalFrame {
        session_id: SessionId(1),
        cols: 500,
        rows: 4,
        changed: cells
            .chunks(500)
            .enumerate()
            .map(|(y, row)| Row { y: y as u32, cells: row.to_vec() })
            .collect(),
        ..Default::default()
    };
    let compact = pack_frame(&frame).unwrap();
    assert!(compact.styles.len() > 1000, "{}", compact.styles.len());
    assert_eq!(unpack_frame(&compact).unwrap(), frame);

    // A few bytes per row must not become gigabytes of cells.
    let mut bomb = compact.clone();
    bomb.changed = (0..100_000u32)
        .map(|y| CompactRow {
            y,
            runs: vec![CompactRun { style_idx: 0, mode: 0, count: 16_000, utf8: Default::default() }],
        })
        .collect();
    assert!(unpack_frame(&bomb).is_err());
    // One full screen of the largest terminal is still accepted.
    bomb.changed.truncate(2);
    assert_eq!(unpack_frame(&bomb).unwrap().changed.len(), 2);
}
