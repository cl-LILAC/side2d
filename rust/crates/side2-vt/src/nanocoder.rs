//! Read-only activity hints from Nanocoder 1.32.0. Called only for an
//! identified foreground process. Nothing here authorizes terminal input.
use crate::agent_status::plain_row;
use side2_proto::{AgentState, AgentStatusUpdate, TerminalFrame};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum NanocoderScreen {
    Unknown,
    Ready,
    Working,
    Approval,
    Trust,
    Review,
    Question,
}

fn mode(line: &str) -> bool {
    // The narrow footer omits "mode on" and sometimes the Shift+Tab hint.
    [
        "▶ normal",
        "⏵⏵ auto",
        "⏵⏵⏵ yolo",
        "⏸ plan",
        "◈ architect",
        "⏵⏵ headless",
    ]
    .iter()
    .any(|prefix| {
        line.strip_prefix(prefix).is_some_and(|tail| {
            tail.is_empty() || tail.starts_with(' ') || tail.starts_with("-accept ")
        })
    })
}

fn busy(line: &str) -> bool {
    line.strip_prefix(|ch| ('\u{2800}'..='\u{28ff}').contains(&ch))
        .is_some_and(|s| s.starts_with(" Press Esc to cancel"))
}

fn inside(line: &str) -> Option<&str> {
    Some(line.strip_prefix('│')?.strip_suffix('│')?.trim())
}

// Architect uses a single heavy left border, with no rounded box.
// Its heading and file list can scroll off. Match the current controls
// together, including the distinct revision editor below the file list.
fn architect_review(tail: &[String]) -> bool {
    let mut footer = String::new();
    let rows = tail
        .iter()
        .take(14)
        .take_while(|row| row.trim_start().starts_with('┃'))
        .count();
    for row in tail[..rows].iter().rev() {
        let text = row.trim_start().trim_start_matches('┃').trim();
        if !text.is_empty() {
            if !footer.is_empty() {
                footer.push(' ');
            }
            footer.push_str(text);
        }
    }
    (footer.contains("Revert & Revise")
        && footer.ends_with("↑/↓ to move · Enter to select · Esc to keep"))
        || (footer.contains("Press Enter to submit, Escape to go back")
            && footer.ends_with("Restore the files and ask the model to revise its changes"))
}

impl NanocoderScreen {
    pub fn read(frame: &TerminalFrame) -> Self {
        if !frame.is_full_snapshot {
            return Self::Unknown;
        }
        let mut lines = frame
            .changed
            .iter()
            .rev()
            .take(48)
            .map(plain_row)
            .peekable();
        let mut tail = Vec::new();
        // Only use the current controls. The transcript can repeat arbitrary
        // approval text, including the output of a previous CLI session.
        while let Some(mut line) = lines.next() {
            // At 40 columns Ink can wrap just the right-hand box edge.
            // Rejoin only matching corners or vertical edges, and only on
            // the identified TUI. A blank box row has two lone "│" cells.
            let left = match line.as_str() {
                "╮" => Some('╭'),
                "│" => Some('│'),
                "╯" => Some('╰'),
                _ => None,
            };
            if let Some(start) = left {
                if let Some(mut head) = lines.next_if(|row| row.trim_start().starts_with(start)) {
                    head.push_str(&line);
                    line = head;
                }
            }
            let s = line.trim();
            if s.is_empty() {
                continue;
            }
            let top = s.starts_with('╭') && s.ends_with('╮');
            tail.push(line);
            if top {
                break;
            }
        }
        Self::classify(&tail)
    }

    // Non-empty rows in reverse screen order. A ">" disappears as soon as
    // input is typed and the empty placeholder remains visible during work.
    fn classify(tail: &[String]) -> Self {
        if tail.is_empty() {
            return Self::Unknown;
        }
        let has_mode = tail.iter().take(3).any(|s| mode(s.trim()));
        if has_mode && tail.iter().take(4).any(|s| busy(s.trim())) {
            return Self::Working;
        }
        if architect_review(tail) {
            return Self::Review;
        }
        let Some(bottom) = tail
            .iter()
            .take(4)
            .position(|row| row.trim().starts_with("╰─") && row.trim().ends_with("─╯"))
        else {
            return Self::Unknown;
        };
        let rows = &tail[bottom + 1..];
        if has_mode && bottom != 0 {
            let mut input = false;
            for row in rows {
                let s = row.trim();
                if s.starts_with("╭─") && s.ends_with("─╮") && input {
                    return Self::Ready;
                }
                let Some(text) = inside(s) else {
                    return Self::Unknown;
                };
                if busy(text) {
                    return Self::Working;
                }
                input = true;
            }
            return Self::Unknown;
        }
        if bottom != 0
            && !tail[..bottom]
                .iter()
                .all(|s| s.trim_start().starts_with("Artifacts: "))
        {
            return Self::Unknown;
        }

        // Dialog titles and long tool previews can be above the viewport.
        // Assemble a small footer across wraps, without exporting any text.
        let mut footer = String::new();
        for row in rows.iter().take(14).rev() {
            if let Some(text) = inside(row.trim()).filter(|s| !s.is_empty()) {
                if !footer.is_empty() {
                    footer.push(' ');
                }
                footer.push_str(text);
            }
        }
        if footer.ends_with("↑/↓ to move · Enter to select · Esc to cancel")
            || footer.ends_with("Press Enter to submit, Escape to go back")
        {
            Self::Question
        } else if footer.ends_with("↑/↓ to move · Enter to select · Esc to request changes")
            && footer.contains("Yes, execute this plan")
        {
            Self::Review
        } else if footer.ends_with("Press Escape to cancel")
            && (footer.contains("Do you want to execute ")
                || footer.contains("No, cancel execution"))
        {
            Self::Approval
        } else if footer.contains("Yes, proceed")
            && footer.ends_with("No, exit")
            && (footer.contains("Do you trust the files in this folder?")
                || footer.contains("Nanocoder may read, write, or execute"))
        {
            Self::Trust
        } else {
            Self::Unknown
        }
    }

    pub fn apply(self, status: &mut AgentStatusUpdate, working_hint: bool) {
        // Explicit caller reports retain their existing priority. A stale
        // hook cannot mask a current prompt or dialog on this harness.
        if !matches!(status.source.as_str(), "hook" | "unknown" | "process" | "")
            && !status.source.starts_with("screen:")
        {
            return;
        }
        let (state, source, detail) = match self {
            Self::Ready | Self::Unknown if working_hint => (AgentState::Working, "hook", "Working"),
            Self::Ready => (AgentState::Idle, "screen:prompt", "Ready for input"),
            Self::Working => (AgentState::Working, "screen:working", "Working"),
            Self::Approval => (
                AgentState::Blocked,
                "screen:approval",
                "Tool approval required",
            ),
            Self::Trust => (
                AgentState::Blocked,
                "screen:approval",
                "Review folder trust",
            ),
            Self::Question => (AgentState::Blocked, "screen:question", "Waiting for answer"),
            Self::Review => (AgentState::Blocked, "screen:approval", "Review required"),
            Self::Unknown => (AgentState::Unknown, "unknown", ""),
        };
        status.state = state;
        status.source = source.into();
        status.detail = detail.into();
        status.seq = 0;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn classify(text: &str) -> NanocoderScreen {
        let lines = text.lines().rev().map(str::to_string).collect::<Vec<_>>();
        NanocoderScreen::classify(&lines)
    }

    #[test]
    fn visible_controls_over_history_and_stale_working_hook() {
        let mut update = AgentStatusUpdate {
            harness: "nanocoder".into(),
            state: AgentState::Working,
            source: "hook".into(),
            ..Default::default()
        };
        for mode in [
            "▶ normal",
            "⏵⏵ auto-accept mode on",
            "⏵⏵⏵ yolo",
            "⏸ plan",
            "◈ architect",
        ] {
            let text = format!(
                "│ Press Escape to cancel │\n╰────╯\n╭────╮\n│ draft text │\n╰────╯\n{mode} (Shift+Tab to cycle)"
            );
            let observed = classify(&text);
            assert_eq!(observed, NanocoderScreen::Ready);
            observed.apply(&mut update, false);
            assert_eq!(update.state, AgentState::Idle);
            assert!(!update.detail.contains("draft"));
        }
        assert_eq!(
            classify("╭────╮\n│ > Ask anything... │\n│ ⠙ Press Esc to cancel · ctrl-o expand │\n╰────╯\n▶ normal"),
            NanocoderScreen::Working
        );
        assert_eq!(
            classify("Allow once\n> Ask anything...\n▶ normal"),
            NanocoderScreen::Unknown
        );
        assert_eq!(
            classify("╭──╮\n│ > text │\n╰──╯\n$ "),
            NanocoderScreen::Unknown
        );
    }

    #[test]
    fn transient_hint_covers_fast_turns_but_never_hides_an_approval() {
        let mut update = AgentStatusUpdate::default();
        NanocoderScreen::Ready.apply(&mut update, true);
        assert_eq!(update.state, AgentState::Working);
        NanocoderScreen::Ready.apply(&mut update, false);
        assert_eq!(update.state, AgentState::Idle);
        let review = classify("╭────╮\n│ Yes, execute this plan │\n│ ↑/↓ to move · Enter to select · Esc to request changes │\n╰────╯\nArtifacts: Plan");
        assert_eq!(review, NanocoderScreen::Review);
        review.apply(&mut update, true);
        assert_eq!(update.state, AgentState::Blocked);
    }

    #[test]
    fn architect_menu_and_revision_editor_need_current_controls() {
        let menu = "   ┃ > Keep\n   ┃ Revert\n   ┃ Revert & Revise\n   ┃\n   ┃ Keep all changes made during this Architect turn\n   ┃ ↑/↓ to move · Enter to select · Esc\n   ┃ to keep\n   ┃";
        let revise = "┃ > draft\n┃ Press Enter to submit, Escape to go back\n┃ Restore the files and ask the model\n┃ to revise its changes\n┃";
        for text in [menu, revise] {
            assert_eq!(classify(text), NanocoderScreen::Review);
            assert_eq!(classify(&format!("{text}\n$")), NanocoderScreen::Unknown);
            assert_eq!(
                classify(&format!("{text}\n╭────╮\n│ > │\n╰────╯\n◈ architect")),
                NanocoderScreen::Ready
            );
        }
        assert_eq!(
            classify("┃ ↑/↓ to move · Enter to select · Esc to keep"),
            NanocoderScreen::Unknown
        );
    }

    #[test]
    fn trust_approval_and_questions_have_distinct_details() {
        let mut update = AgentStatusUpdate::default();
        for (text, kind) in [
            (
                "│ Do you trust the files in this folder? │\n│ > Yes, proceed │\n│ No, exit │",
                NanocoderScreen::Trust,
            ),
            (
                "│ No, cancel execution │\n│ Press Escape to cancel │",
                NanocoderScreen::Approval,
            ),
            (
                "│ ↑/↓ to move · Enter to select · Esc to │\n│ cancel │",
                NanocoderScreen::Question,
            ),
            (
                "│ Press Enter to submit, Escape to go back │",
                NanocoderScreen::Question,
            ),
        ] {
            let observed = classify(&format!("╭────╮\n{text}\n╰────╯"));
            assert_eq!(observed, kind);
            observed.apply(&mut update, false);
            assert_eq!(update.state, AgentState::Blocked);
            assert_eq!(
                crate::question_pending(&update),
                kind == NanocoderScreen::Question
            );
        }
        update.source = "report".into();
        NanocoderScreen::Ready.apply(&mut update, false);
        assert_eq!(update.state, AgentState::Blocked);
        assert_eq!(update.source, "report");
    }
}
