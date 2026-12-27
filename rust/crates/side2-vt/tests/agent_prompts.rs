//! Prompt recognition drives both Workbench badges and the native submit guard.
use side2_proto::{
    AgentReport, AgentState, AgentStatusUpdate, Cell, Cursor, Row, SessionId, TerminalFrame,
};
use side2_vt::{empty_agent_prompt, question_pending, valid_agent_text, AgentStatusTracker};

fn line(screen: &mut TerminalFrame, y: usize, text: &str) {
    let mut cells = vec![Cell::default(); usize::from(screen.cols)];
    for (x, ch) in text.chars().enumerate() {
        cells[x].grapheme.push(ch as u32);
    }
    screen.changed[y] = Row { y: y as u32, cells };
}

fn prompt(y: usize, text: &str) -> TerminalFrame {
    let mut screen = TerminalFrame {
        cols: 80,
        rows: 24,
        cursor: Cursor {
            x: 2,
            y: y as u16,
            visible: true,
            ..Default::default()
        },
        is_full_snapshot: true,
        changed: vec![Row::default(); 24],
        ..Default::default()
    };
    for index in 0..24 {
        line(&mut screen, index, "");
    }
    let rule = "─".repeat(80);
    line(&mut screen, y - 1, &rule);
    line(&mut screen, y, text);
    line(&mut screen, y + 1, &rule);
    line(
        &mut screen,
        y + 2,
        "? for shortcuts                         model",
    );
    screen
}

#[test]
fn only_supported_empty_prompt_layouts_allow_submission() {
    for (harness, y, text, legacy) in [
        ("claude", 21, "❯\u{a0}", false),
        ("agy", 13, "> ", false),
        ("codex", 21, "› ", true),
        ("claude", 21, "❯ ", true),
        ("agy", 21, "> ", true),
    ] {
        let frame = prompt(y, text);
        assert!(empty_agent_prompt(&frame, harness, true), "{harness} {y}");
        assert_eq!(empty_agent_prompt(&frame, harness, false), legacy);
    }
    for (harness, y, text) in [
        ("agy", 21, "❯\u{a0}"),
        ("claude", 13, "> "),
        ("codex", 13, "› "),
        ("claude", 13, "❯\u{a0}"),
        ("claude", 21, "❯\u{a0}draft"),
        ("claude", 21, "❯\u{a0}\u{a0}"),
        ("claude", 21, "❯\u{200b}"),
        ("agy", 13, "> draft"),
        ("agy", 21, "> Auto mode: please fix this"),
    ] {
        assert!(
            !empty_agent_prompt(&prompt(y, text), harness, true),
            "{harness} {text:?}"
        );
    }

    // Antigravity CLI 1.6.4 renders built-in mode hints inside the empty `>` prompt at cursor.x == 2.
    for placeholder in [
        "> Accept-edits mode: file edits auto-approved (shift+tab to cycle)",
        "> Auto mode: edits & safe commands auto-approved (shift+tab to cycle)",
        "> Best-of-N mode: parallel arms, /model to pick models (shift+tab to cycle)",
        "> Plan mode: research & plan only (shift+tab to cycle)",
    ] {
        for y in [13usize, 21usize] {
            let f = prompt(y, placeholder);
            assert!(empty_agent_prompt(&f, "agy", true), "y={y} {placeholder}");
            let mut moved_cursor = f.clone();
            moved_cursor.cursor.x = 1;
            assert!(!empty_agent_prompt(&moved_cursor, "agy", true));
        }
    }
}

#[test]
fn incomplete_frames_and_pending_work_block_submission() {
    for (harness, y, text) in [("claude", 21, "❯\u{a0}"), ("agy", 13, "> ")] {
        let good = prompt(y, text);
        let reject = |update: &dyn Fn(&mut TerminalFrame)| {
            let mut frame = good.clone();
            update(&mut frame);
            assert!(!empty_agent_prompt(&frame, harness, true), "{harness}");
        };
        reject(&|f| f.cursor.visible = false);
        reject(&|f| f.cursor.x = 0);
        reject(&|f| f.is_full_snapshot = false);
        reject(&|f| {
            f.changed.pop();
        });
        reject(&|f| line(f, y - 1, ""));
        reject(&|f| line(f, y + 1, "draft continuation"));
        for marker in [
            "• Working (1s • esc to interrupt)",
            "esc to cancel",
            "Do you want to proceed?",
            "Waiting for approval",
            "tab to queue",
            "Pasted content",
            "Queued follow-up",
        ] {
            reject(&|f| line(f, y - 2, marker));
        }
        if harness == "agy" {
            reject(&|f| line(f, 15, ""));
            reject(&|f| line(f, 23, "unrelated text"));
        }
    }
}

fn observe(tracker: &mut AgentStatusTracker, lines: &[&str]) -> AgentStatusUpdate {
    tracker.observe_screen(
        &lines
            .iter()
            .map(|line| line.to_string())
            .collect::<Vec<_>>(),
    );
    tracker.status().clone()
}

#[test]
fn async_questions_keep_activity_without_exposing_choices() {
    let mut tracker = AgentStatusTracker::new(SessionId(7));
    tracker.set_identity("codex", "");
    let working = "• Working (1s • esc to interrupt)";
    let queue = "• Queued follow-up inputs";
    let footer = "enter submit   ⌃] skip   ⇧→ main prompt";
    let prompt = "› Ask Codex to do anything";
    for lines in [
        vec![
            working,
            queue,
            "? 2 questions · 15s",
            "⇧← to answer",
            prompt,
        ],
        vec![
            working,
            queue,
            "1 of 2",
            "Do you want to proceed?",
            "› 1. PRIVATE",
            "  2. Other",
            footer,
            "⇧← next question",
        ],
        vec![
            working,
            queue,
            "A draft",
            "enter submit   ⌃] skip",
            "⌥↓ prev question   ⌥↑ queued messages",
        ],
    ] {
        let status = observe(&mut tracker, &lines);
        assert_eq!(status.state, AgentState::Working);
        assert!(question_pending(&status), "{lines:?}");
        assert!(!status.detail.contains("PRIVATE"));
    }
    for lines in [
        vec![working, prompt],
        vec![
            working,
            "What is a question?",
            "? 2 questions",
            "› draft",
            "? for shortcuts",
        ],
        vec![working, queue, "↳ unrelated follow-up", "› draft"],
        vec![
            "I can submit this, skip the main prompt and keep working.",
            working,
            prompt,
        ],
        vec![
            "? 1 question",
            "How do I decide what to answer",
            working,
            prompt,
        ],
        vec![working, queue, "? 0 questions", "⇧← to answer"],
    ] {
        let status = observe(&mut tracker, &lines);
        assert!(!question_pending(&status), "{lines:?}");
        assert_eq!(status.state, AgentState::Working);
    }
    assert!(question_pending(&observe(
        &mut tracker,
        &["? 2 questions · 15s", "⇧← to answer"]
    )));
    assert!(question_pending(&observe(&mut tracker, &[footer])));
    let idle = observe(
        &mut tracker,
        &[queue, "? 1 question", "⇧← to answer", "› Type a message"],
    );
    assert!(question_pending(&idle));
    assert_eq!(idle.state, AgentState::Idle);
    assert_eq!(
        observe(&mut tracker, &["Do you want to proceed?", "yes, allow"]).state,
        AgentState::Blocked
    );
    tracker.apply_report(AgentReport {
        session_id: SessionId(7),
        state: AgentState::Working,
        source: "hook".into(),
        harness: "codex".into(),
        seq: 2,
        ..Default::default()
    });
    let pending = observe(&mut tracker, &[queue, "Free text", footer]);
    assert!(question_pending(&pending));
    assert_eq!(pending.state, AgentState::Working);
    assert!(!question_pending(&observe(&mut tracker, &["› draft"])));
    tracker.set_identity("agy", "");
    assert!(!question_pending(&observe(
        &mut tracker,
        &[working, queue, "? 1 question", "⇧← to answer"]
    )));
}

#[test]
fn message_text_limits_are_in_utf8_bytes() {
    assert!(valid_agent_text("Review こんにちは"));
    assert!(valid_agent_text(&"é".repeat(1024)));
    assert!(!valid_agent_text(&"é".repeat(1025)));
    for text in [
        "",
        " ",
        " /run",
        "/quit",
        "!cmd",
        "\t",
        "hello\nworld",
        "hello\r",
        "x\x1b[200~",
        "x\x7f",
        "x\u{9b}",
        "x\u{2028}",
        "a\0b",
    ] {
        assert!(!valid_agent_text(text), "{text:?}");
    }
}
