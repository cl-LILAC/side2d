//! Reconnects ask for the latest value of each changed row. The current
//! screen already owns those values, so history needs only the generations.

use std::borrow::Cow;

use side2_proto::{Generation, Row, SessionId, TerminalFrame};

const REPLAY_WINDOW: u64 = 32;

/// A complete PTY screen with the same replay window for local and held PTYs.
pub struct TerminalScreen {
    frame: TerminalFrame,
    oldest_base: Generation,
    changed_at: Vec<Generation>,
}

impl TerminalScreen {
    /// Initialize an empty screen before the first capture or holder handshake.
    pub fn new(session_id: SessionId, cols: u16, rows: u16) -> Self {
        Self {
            frame: TerminalFrame {
                session_id,
                cols,
                rows,
                is_full_snapshot: true,
                ..Default::default()
            },
            oldest_base: Generation(0),
            changed_at: Vec::new(),
        }
    }

    /// The latest complete screen, including cursor and active screen metadata.
    pub fn current(&self) -> &TerminalFrame {
        &self.frame
    }

    /// Consume one publication. Rows are indexed by their screen coordinates,
    /// so repeated changes replace the same slot and replay stays in row order.
    pub fn apply(&mut self, mut update: TerminalFrame) {
        let generation = update.generation;
        let rows = usize::from(update.rows);
        if update.is_full_snapshot
            || self.frame.cols != update.cols
            || self.changed_at.len() != rows
            || self.frame.generation.0.checked_add(1) != Some(generation.0)
        {
            // Deltas cannot bridge a resize, a new snapshot or a gap.
            self.oldest_base = generation;
            self.changed_at.clear();
            self.changed_at.resize(rows, generation);
        }
        if update.is_full_snapshot
            && update.changed.len() == rows
            && update
                .changed
                .iter()
                .enumerate()
                .all(|(y, row)| row.y as usize == y)
        {
            self.frame = update;
            return;
        }

        let mut screen = std::mem::take(&mut self.frame.changed);
        if update.is_full_snapshot {
            screen.clear();
        } else {
            screen.truncate(rows);
        }
        screen.extend((screen.len()..rows).map(|y| Row {
            y: y as u32,
            cells: Vec::new(),
        }));
        for row in update.changed {
            let y = row.y as usize;
            if y < rows {
                screen[y] = row;
                self.changed_at[y] = generation;
            }
        }
        update.changed = screen;
        update.is_full_snapshot = true;
        self.frame = update;
    }

    /// Return a full snapshot for a fresh or stale observer. A viewer with a
    /// usable base gets only the latest rows written since that generation.
    pub fn attach(&self, seen: Generation) -> Cow<'_, TerminalFrame> {
        let current = &self.frame;
        if seen.0 == 0
            || seen < self.oldest_base
            || seen > current.generation
            || current.generation.0 - seen.0 > REPLAY_WINDOW
        {
            return Cow::Borrowed(current);
        }
        let changed = self
            .changed_at
            .iter()
            .zip(&current.changed)
            .filter(|(generation, _)| **generation > seen)
            .map(|(_, row)| row.clone())
            .collect();
        Cow::Owned(TerminalFrame {
            is_full_snapshot: false,
            changed,
            ..*current
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use side2_proto::Cell;
    use std::collections::BTreeMap;

    fn row(y: u32, ch: u32) -> Row {
        Row {
            y,
            cells: vec![Cell {
                grapheme: vec![ch],
                ..Default::default()
            }],
        }
    }

    // Reference implementation of the previous 32-frame ring. A later
    // version of a row overwrites earlier versions from the same window.
    fn replay(
        history: &[TerminalFrame],
        current: &TerminalFrame,
        seen: Generation,
    ) -> TerminalFrame {
        if seen.0 == 0 || seen > current.generation || seen.0 + 1 < history[0].generation.0 {
            return current.clone();
        }
        let mut latest = BTreeMap::new();
        for frame in history.iter().filter(|frame| frame.generation > seen) {
            if frame.is_full_snapshot {
                return current.clone();
            }
            for row in &frame.changed {
                latest.insert(row.y, row.clone());
            }
        }
        TerminalFrame {
            is_full_snapshot: false,
            changed: latest.into_values().collect(),
            ..*current
        }
    }

    #[test]
    fn reconnect_matches_frame_ring_across_resize_and_cursor_updates() {
        let mut screen = TerminalScreen::new(SessionId(7), 1, 8);
        let mut history = Vec::new();
        let mut rows = Vec::new();
        for n in 1u64..=120 {
            let height = if (42..=79).contains(&n) { 4 } else { 8 };
            let full = matches!(n, 1 | 42 | 43 | 80);
            let mut update = TerminalFrame {
                session_id: SessionId(7),
                generation: Generation(n),
                cols: 1,
                rows: height,
                active_screen: u8::from((43..80).contains(&n)),
                is_full_snapshot: full,
                ..Default::default()
            };
            update.cursor.y = n as u16 % height;
            update.cursor.visible = n % 2 == 0;
            if full {
                rows = (0..u32::from(height)).map(|y| row(y, 32 + y)).collect();
                update.changed = rows.clone();
            } else if n % 4 != 0 {
                for y in [height - 1, n as u16 % (height - 1)] {
                    let r = row(y.into(), 0x400 + n as u32);
                    rows[usize::from(y)] = r.clone();
                    update.changed.push(r);
                }
            }
            let current = TerminalFrame {
                changed: rows.clone(),
                is_full_snapshot: true,
                ..update
            };
            history.push(update.clone());
            screen.apply(update);
            assert_eq!(screen.current(), &current);
            assert_eq!(screen.changed_at.len(), usize::from(height));
            let recent = &history[history.len().saturating_sub(32)..];
            for seen in 0..=n + 1 {
                assert_eq!(
                    screen.attach(Generation(seen)).into_owned(),
                    replay(recent, &current, Generation(seen)),
                    "generation {n}, observer {seen}"
                );
            }
        }
    }

    #[test]
    fn resets_discard_old_rows_and_cannot_replay_across_a_gap() {
        let mut screen = TerminalScreen::new(SessionId(1), 1, 2);
        let mut update = TerminalFrame {
            session_id: SessionId(1),
            generation: Generation(3),
            cols: 1,
            rows: 2,
            changed: vec![row(0, 97), row(1, 98)],
            is_full_snapshot: true,
            ..Default::default()
        };
        screen.apply(update.clone());
        update.generation = Generation(5);
        update.changed = vec![row(1, 99)];
        update.is_full_snapshot = false;
        screen.apply(update.clone());
        assert!(screen.attach(Generation(3)).is_full_snapshot);
        assert!(matches!(screen.attach(Generation(0)), Cow::Borrowed(_)));
        assert_eq!(screen.current().changed, vec![row(0, 97), row(1, 99)]);
        update.generation = Generation(1);
        update.is_full_snapshot = true;
        screen.apply(update);
        assert!(screen.current().changed[0].cells.is_empty());
        assert!(screen.attach(Generation(1)).changed.is_empty());
    }
}
