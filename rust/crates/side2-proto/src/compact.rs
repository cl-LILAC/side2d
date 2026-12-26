//! CompactTerminalFrame packing/unpacking, S2F2 WebSocket binary encoding,
//! and Prompt V1 <-> V2 conversions.

use crate::types::*;
use crate::{Problem, WireBytes, WireResult};

fn append_utf8_cp(out: &mut Vec<u8>, mut cp: u32) {
    if cp > 0x10ffff || (0xd800..=0xdfff).contains(&cp) {
        cp = 0xfffd;
    }
    let ch = char::from_u32(cp).unwrap_or('\u{fffd}');
    let mut buf = [0u8; 4];
    out.extend_from_slice(ch.encode_utf8(&mut buf).as_bytes());
}

fn style_key(s: &CellStyle) -> u64 {
    let mut k = (s.fg.tag as u64)
        | ((s.fg.index as u64) << 2)
        | ((s.fg.r as u64) << 10)
        | ((s.fg.g as u64) << 18)
        | ((s.fg.b as u64) << 26);
    k ^= ((s.bg.tag as u64)
        | ((s.bg.index as u64) << 2)
        | ((s.bg.r as u64) << 10)
        | ((s.bg.g as u64) << 18)
        | ((s.bg.b as u64) << 26))
        .wrapping_mul(0x9e37_79b9_7f4a_7c15);
    k ^= ((s.attrs as u64) | ((s.underline as u64) << 8) | ((s.wide as u64) << 16))
        .wrapping_mul(0xbf58_476d_1ce4_e5b9);
    k
}

pub fn pack_frame(frame: &TerminalFrame) -> WireResult<CompactTerminalFrame> {
    let mut styles: Vec<CellStyle> = Vec::new();
    // Style indices by `style_key`. Distinct styles can share a key, so a
    // key maps to every index that has it.
    let mut by_key: std::collections::HashMap<u64, Vec<u16>> = std::collections::HashMap::new();
    let mut changed = Vec::with_capacity(frame.changed.len());

    let mut intern_style = |c: &Cell| -> WireResult<u16> {
        let st = CellStyle {
            fg: c.fg,
            bg: c.bg,
            attrs: c.attrs,
            underline: c.underline,
            wide: c.wide,
        };
        // Neighbouring cells nearly always share a style.
        if styles.last() == Some(&st) {
            return Ok((styles.len() - 1) as u16);
        }
        let same_key = by_key.entry(style_key(&st)).or_default();
        if let Some(&idx) = same_key.iter().find(|&&i| styles[i as usize] == st) {
            return Ok(idx);
        }
        if styles.len() >= 65535 {
            return Err(Problem::limit("too many styles in compact frame"));
        }
        let idx = styles.len() as u16;
        styles.push(st);
        same_key.push(idx);
        Ok(idx)
    };

    for row in &frame.changed {
        let mut runs: Vec<CompactRun> = Vec::new();
        for cell in &row.cells {
            let sidx = intern_style(cell)?;
            if cell.grapheme.is_empty() {
                if let Some(last) = runs.last_mut() {
                    if last.mode == 0 && last.style_idx == sidx && last.count < 65535 {
                        last.count += 1;
                        continue;
                    }
                }
                runs.push(CompactRun {
                    style_idx: sidx,
                    mode: 0,
                    count: 1,
                    utf8: WireBytes::default(),
                });
            } else if cell.grapheme.len() == 1 && cell.grapheme[0] == 0x20 {
                if let Some(last) = runs.last_mut() {
                    if last.mode == 1 && last.style_idx == sidx && last.count < 65535 {
                        last.count += 1;
                        continue;
                    }
                }
                runs.push(CompactRun {
                    style_idx: sidx,
                    mode: 1,
                    count: 1,
                    utf8: WireBytes::default(),
                });
            } else if cell.grapheme.len() == 1 {
                if let Some(last) = runs.last_mut() {
                    if last.mode == 2 && last.style_idx == sidx && last.count < 65535 {
                        append_utf8_cp(&mut last.utf8.0, cell.grapheme[0]);
                        last.count += 1;
                        continue;
                    }
                }
                let mut utf8 = Vec::new();
                append_utf8_cp(&mut utf8, cell.grapheme[0]);
                runs.push(CompactRun {
                    style_idx: sidx,
                    mode: 2,
                    count: 1,
                    utf8: WireBytes(utf8),
                });
            } else {
                let mut utf8 = Vec::new();
                for &cp in &cell.grapheme {
                    append_utf8_cp(&mut utf8, cp);
                }
                if let Some(last) = runs.last_mut() {
                    if last.mode == 3
                        && last.style_idx == sidx
                        && last.utf8.0 == utf8
                        && last.count < 65535
                    {
                        last.count += 1;
                        continue;
                    }
                }
                runs.push(CompactRun {
                    style_idx: sidx,
                    mode: 3,
                    count: 1,
                    utf8: WireBytes(utf8),
                });
            }
        }
        changed.push(CompactRow { y: row.y, runs });
    }

    Ok(CompactTerminalFrame {
        session_id: frame.session_id,
        generation: frame.generation,
        is_full_snapshot: frame.is_full_snapshot,
        cols: frame.cols,
        rows: frame.rows,
        active_screen: frame.active_screen,
        cursor: frame.cursor,
        styles,
        changed,
    })
}

pub fn unpack_frame(frame: &CompactTerminalFrame) -> WireResult<TerminalFrame> {
    const MAX_ROW_CELLS: usize = 16384;
    // A run of thousands of cells takes a few bytes on the wire, so a small
    // frame could otherwise expand to gigabytes. A terminal has at most
    // 32768 cells; this leaves room for eight screens of rows.
    const MAX_FRAME_CELLS: usize = 1 << 18;
    let mut changed = Vec::with_capacity(frame.changed.len().min(1024));
    let mut frame_cells = 0usize;

    for crow in &frame.changed {
        let row_budget = MAX_ROW_CELLS.min(MAX_FRAME_CELLS - frame_cells);
        if crow.runs.iter().map(|r| r.count as usize).sum::<usize>() > row_budget {
            return Err(Problem::invalid("malformed IPC payload"));
        }
        let mut cells = Vec::new();
        for run in &crow.runs {
            let st = frame
                .styles
                .get(run.style_idx as usize)
                .ok_or_else(|| Problem::invalid("malformed IPC payload"))?;
            match run.mode {
                0 => {
                    if cells.len() + (run.count as usize) > MAX_ROW_CELLS {
                        return Err(Problem::invalid("malformed IPC payload"));
                    }
                    let blank = Cell {
                        grapheme: Vec::new(),
                        fg: st.fg,
                        bg: st.bg,
                        attrs: st.attrs,
                        underline: st.underline,
                        wide: st.wide,
                    };
                    cells.extend(std::iter::repeat_n(blank, run.count as usize));
                }
                1 => {
                    if cells.len() + (run.count as usize) > MAX_ROW_CELLS {
                        return Err(Problem::invalid("malformed IPC payload"));
                    }
                    let space = Cell {
                        grapheme: vec![0x20],
                        fg: st.fg,
                        bg: st.bg,
                        attrs: st.attrs,
                        underline: st.underline,
                        wide: st.wide,
                    };
                    cells.extend(std::iter::repeat_n(space, run.count as usize));
                }
                2 => {
                    let s = std::str::from_utf8(&run.utf8.0)
                        .map_err(|_| Problem::invalid("malformed IPC payload"))?;
                    let mut decoded = 0u32;
                    for ch in s.chars() {
                        if cells.len() >= MAX_ROW_CELLS {
                            return Err(Problem::invalid("malformed IPC payload"));
                        }
                        cells.push(Cell {
                            grapheme: vec![ch as u32],
                            fg: st.fg,
                            bg: st.bg,
                            attrs: st.attrs,
                            underline: st.underline,
                            wide: st.wide,
                        });
                        decoded += 1;
                    }
                    if decoded != run.count as u32 {
                        return Err(Problem::invalid("malformed IPC payload"));
                    }
                }
                3 => {
                    if cells.len() + (run.count as usize) > MAX_ROW_CELLS {
                        return Err(Problem::invalid("malformed IPC payload"));
                    }
                    let s = std::str::from_utf8(&run.utf8.0)
                        .map_err(|_| Problem::invalid("malformed IPC payload"))?;
                    let grapheme: Vec<u32> = s.chars().map(|c| c as u32).collect();
                    if grapheme.is_empty() {
                        return Err(Problem::invalid("malformed IPC payload"));
                    }
                    let cluster = Cell {
                        grapheme,
                        fg: st.fg,
                        bg: st.bg,
                        attrs: st.attrs,
                        underline: st.underline,
                        wide: st.wide,
                    };
                    cells.extend(std::iter::repeat_n(cluster, run.count as usize));
                }
                _ => return Err(Problem::invalid("malformed IPC payload")),
            }
        }
        frame_cells += cells.len();
        changed.push(Row { y: crow.y, cells });
    }

    Ok(TerminalFrame {
        session_id: frame.session_id,
        generation: frame.generation,
        is_full_snapshot: frame.is_full_snapshot,
        cols: frame.cols,
        rows: frame.rows,
        active_screen: frame.active_screen,
        cursor: frame.cursor,
        changed,
    })
}

/// Encode a `TerminalFrame` into the `side2.v2` "S2F2" little-endian binary frame payload.
pub fn encode_s2f2_frame(frame: &TerminalFrame) -> Vec<u8> {
    struct Run {
        style: CellStyle,
        repeat_or_len: u16,
        text: Vec<u8>,
    }

    let mut out = Vec::with_capacity(32 + frame.changed.len() * 64);
    out.extend_from_slice(b"S2F2");
    let mut flags = 0u8;
    if frame.is_full_snapshot {
        flags |= 1 << 0;
    }
    if frame.active_screen != 0 {
        flags |= 1 << 1;
    }
    if frame.cursor.visible {
        flags |= 1 << 2;
    }
    out.push(flags);
    out.push(frame.cursor.style);
    out.extend_from_slice(&frame.cols.to_le_bytes());
    out.extend_from_slice(&frame.rows.to_le_bytes());
    out.extend_from_slice(&frame.cursor.x.to_le_bytes());
    out.extend_from_slice(&frame.cursor.y.to_le_bytes());
    let dirty_count = frame.changed.len().min(65535) as u16;
    out.extend_from_slice(&dirty_count.to_le_bytes());
    out.extend_from_slice(&frame.session_id.0.to_le_bytes());
    out.extend_from_slice(&frame.generation.0.to_le_bytes());

    // A plain text run can span an entire row. Reuse the temporary character
    // buffer instead of allocating a Vec for every non-space cell.
    let mut utf8 = Vec::new();
    for row in frame.changed.iter().take(dirty_count as usize) {
        let mut runs: Vec<Run> = Vec::with_capacity(8);
        for cell in &row.cells {
            let st = CellStyle {
                fg: cell.fg,
                bg: cell.bg,
                attrs: cell.attrs,
                underline: cell.underline,
                wide: cell.wide,
            };
            let is_space =
                cell.grapheme.is_empty() || (cell.grapheme.len() == 1 && cell.grapheme[0] == 0x20);
            if is_space {
                if let Some(last) = runs.last_mut() {
                    if last.text.is_empty() && last.style == st && last.repeat_or_len < 65535 {
                        last.repeat_or_len += 1;
                        continue;
                    }
                }
                runs.push(Run {
                    style: st,
                    repeat_or_len: 1,
                    text: Vec::new(),
                });
            } else {
                utf8.clear();
                for &cp in &cell.grapheme {
                    append_utf8_cp(&mut utf8, cp);
                }
                if let Some(last) = runs.last_mut() {
                    if !last.text.is_empty()
                        && last.style == st
                        && last.repeat_or_len < 65535
                        && last.text.len() + utf8.len() <= 65535
                    {
                        last.text.extend_from_slice(&utf8);
                        last.repeat_or_len += 1;
                        continue;
                    }
                }
                if utf8.len() > 65535 {
                    utf8.truncate(65535);
                }
                runs.push(Run {
                    style: st,
                    repeat_or_len: 1,
                    text: std::mem::take(&mut utf8),
                });
            }
            if runs.len() >= 65535 {
                break;
            }
        }

        out.extend_from_slice(&(row.y as u16).to_le_bytes());
        out.extend_from_slice(&(runs.len() as u16).to_le_bytes());
        for r in &runs {
            let fg = r.style.fg;
            let bg = r.style.bg;
            out.push(fg.tag as u8);
            out.push(if fg.tag == ColorTag::Palette {
                fg.index
            } else {
                fg.r
            });
            out.push(fg.g);
            out.push(fg.b);
            out.push(bg.tag as u8);
            out.push(if bg.tag == ColorTag::Palette {
                bg.index
            } else {
                bg.r
            });
            out.push(bg.g);
            out.push(bg.b);
            out.push(r.style.attrs);
            out.push(r.style.underline);
            out.push(r.style.wide);
            out.push(0); // reserved
            out.extend_from_slice(&r.repeat_or_len.to_le_bytes());
            out.extend_from_slice(&(r.text.len() as u16).to_le_bytes());
            out.extend_from_slice(&r.text);
        }
    }

    out
}

pub fn encode_stream_s2f2_frame(frame: &TerminalFrame, stream_id: u64) -> Vec<u8> {
    let mut bytes = encode_s2f2_frame(frame);
    if stream_id != 0 {
        bytes[4] |= 8;
        bytes.extend_from_slice(&stream_id.to_le_bytes());
    }
    bytes
}

pub fn downgrade_prompt_v1(p: &PromptV2Opened) -> PromptOpened {
    if let Some(q0) = p.questions.first() {
        PromptOpened {
            daemon_id: p.daemon_id,
            session_id: p.session_id,
            prompt_id: p.prompt_id,
            prompt_epoch: p.prompt_epoch,
            question: q0.question.clone(),
            options: q0.options.iter().map(|o| o.label.clone()).collect(),
        }
    } else {
        PromptOpened {
            daemon_id: p.daemon_id,
            session_id: p.session_id,
            prompt_id: p.prompt_id,
            prompt_epoch: p.prompt_epoch,
            question: p.title.clone(),
            options: Vec::new(),
        }
    }
}

pub fn upgrade_prompt_v1(p: &PromptOpened) -> PromptV2Opened {
    PromptV2Opened {
        daemon_id: p.daemon_id,
        session_id: p.session_id,
        prompt_id: p.prompt_id,
        prompt_epoch: p.prompt_epoch,
        title: String::new(),
        questions: vec![PromptQuestionSpec {
            id: "q1".to_string(),
            header: String::new(),
            question: p.question.clone(),
            options: p
                .options
                .iter()
                .map(|label| PromptOptionSpec {
                    label: label.clone(),
                    description: String::new(),
                    recommended: false,
                })
                .collect(),
            multi_select: false,
            allow_custom: false,
            custom_placeholder: String::new(),
        }],
    }
}

pub fn downgrade_result_v1(r: &PromptV2Result) -> PromptResult {
    PromptResult {
        prompt_id: r.prompt_id,
        prompt_epoch: r.prompt_epoch,
        status: r.status.clone(),
        option_index: r.option_index,
    }
}

pub fn upgrade_result_v1(r: &PromptResult, prompt: Option<&PromptV2Opened>) -> PromptV2Result {
    let mut answers = Vec::new();
    if r.status == "answered" && r.option_index >= 0 {
        let q0 = prompt.and_then(|p| p.questions.first());
        let id = q0.map(|q| q.id.clone()).unwrap_or_else(|| "q1".to_string());
        let mut selected_labels = Vec::new();
        let mut answer = String::new();
        if let Some(q) = q0 {
            if let Some(opt) = q.options.get(r.option_index as usize) {
                selected_labels.push(opt.label.clone());
                answer = opt.label.clone();
            }
        }
        answers.push(PromptQuestionResult {
            id,
            question_index: 0,
            option_index: r.option_index,
            selected_indices: vec![r.option_index],
            selected_labels,
            custom_text: String::new(),
            answer,
        });
    }
    PromptV2Result {
        prompt_id: r.prompt_id,
        prompt_epoch: r.prompt_epoch,
        status: r.status.clone(),
        option_index: r.option_index,
        answers,
    }
}

pub fn upgrade_answer_v1(a: &PromptAnswer) -> PromptV2Answer {
    if a.option_index == -1 {
        PromptV2Answer {
            prompt_id: a.prompt_id,
            prompt_epoch: a.prompt_epoch,
            request_id: a.request_id.clone(),
            cancel: true,
            answers: Vec::new(),
        }
    } else {
        PromptV2Answer {
            prompt_id: a.prompt_id,
            prompt_epoch: a.prompt_epoch,
            request_id: a.request_id.clone(),
            cancel: false,
            answers: vec![PromptQuestionAnswer {
                id: String::new(),
                question_index: 0,
                option_index: a.option_index,
                selected_indices: vec![a.option_index],
                custom_text: String::new(),
            }],
        }
    }
}
