//! Safe Rust wrapper around statically linked `libghostty-vt.a`, full PTY
//! `Terminal` owner, and unified `AgentStatusTracker`.

pub mod agent_status;
mod nanocoder;
pub mod pty;
mod screen;

pub use agent_status::*;
pub use nanocoder::NanocoderScreen;
pub use pty::{steady_now_ms, wall_now_ms, Terminal, SYNC_HOLD_TIMEOUT_MS};
pub use screen::TerminalScreen;

use std::ffi::c_void;
use std::ptr::NonNull;

use side2_proto::{
    Cell, Color, ColorTag, Cursor, Generation, Problem, Row, SessionId, TerminalFrame,
};

#[repr(C)]
struct Side2Vt {
    _private: [u8; 0],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct VtCallbacks {
    pub ctx: *mut c_void,
    pub bell: Option<extern "C" fn(*mut c_void)>,
    pub notify: Option<extern "C" fn(*mut c_void, *const u8, usize, *const u8, usize)>,
    pub semantic_prompt: Option<extern "C" fn(*mut c_void, u8, bool, i32)>,
    pub write_pty: Option<extern "C" fn(*mut c_void, *const u8, usize)>,
    pub render_hold: Option<extern "C" fn(*mut c_void, bool)>,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct Side2VtColor {
    tag: u8,
    index: u8,
    r: u8,
    g: u8,
    b: u8,
}

#[repr(C)]
#[derive(Default, Clone, Copy)]
pub struct VtCaptureMeta {
    pub dirty: u8,
    pub active_screen: u8,
    pub cursor_x: u16,
    pub cursor_y: u16,
    pub cursor_visible: u8,
    pub cursor_style: u8,
}

type Side2CellCb = extern "C" fn(
    ctx: *mut c_void,
    y: u32,
    grapheme: *const u32,
    grapheme_len: u32,
    fg: Side2VtColor,
    bg: Side2VtColor,
    attrs: u8,
    underline: u8,
    wide: u8,
);

extern "C" {
    fn side2_vt_new(cols: u16, rows: u16) -> *mut Side2Vt;
    fn side2_vt_set_callbacks(s: *mut Side2Vt, cbs: *const VtCallbacks);
    fn side2_vt_free(s: *mut Side2Vt);
    fn side2_vt_write(s: *mut Side2Vt, bytes: *const u8, len: usize);
    fn side2_vt_release_render_hold(s: *mut Side2Vt);
    fn side2_vt_bracketed_paste_enabled(s: *mut Side2Vt) -> bool;
    fn side2_vt_resize(
        s: *mut Side2Vt,
        cols: u16,
        rows: u16,
        cell_w_px: u16,
        cell_h_px: u16,
    ) -> i32;
    fn side2_vt_active_screen(s: *mut Side2Vt) -> u8;
    fn side2_vt_track_cursor_anchor(s: *mut Side2Vt, screen_out: *mut u8) -> *mut c_void;
    fn side2_vt_anchor_free(anchor: *mut c_void);
    fn side2_vt_anchor_active_y(anchor: *mut c_void) -> i32;
    fn side2_vt_scrollback_rows(s: *mut Side2Vt) -> usize;
    fn side2_vt_read_history_row(
        s: *mut Side2Vt,
        y: u32,
        cb: Side2CellCb,
        ctx: *mut c_void,
    ) -> i32;
    fn side2_vt_capture(
        s: *mut Side2Vt,
        full_override: bool,
        meta_out: *mut VtCaptureMeta,
        cb: Side2CellCb,
        ctx: *mut c_void,
    ) -> i32;
    fn side2_vt_paste(s: *mut Side2Vt, utf8: *const u8, len: usize) -> i32;
    fn side2_vt_encode_key(
        s: *mut Side2Vt,
        key: u32,
        action: u8,
        mods: u16,
        utf8: *const u8,
        utf8_len: usize,
        out_buf: *mut u8,
        out_cap: usize,
        out_len: *mut usize,
    ) -> i32;
}

fn to_color(c: Side2VtColor) -> Color {
    let tag = match c.tag {
        1 => ColorTag::Palette,
        2 => ColorTag::Rgb,
        _ => ColorTag::Default,
    };
    Color {
        tag,
        index: c.index,
        r: c.r,
        g: c.g,
        b: c.b,
    }
}

struct Capture {
    cols: u16,
    rows: Vec<Row>,
}

extern "C" fn collect_cell(
    ctx: *mut c_void,
    y: u32,
    grapheme: *const u32,
    grapheme_len: u32,
    fg: Side2VtColor,
    bg: Side2VtColor,
    attrs: u8,
    underline: u8,
    wide: u8,
) {
    // Both capture entry points lend the synchronous C callback a Capture.
    let capture = unsafe { &mut *ctx.cast::<Capture>() };
    let g = if !grapheme.is_null() && grapheme_len > 0 {
        unsafe { std::slice::from_raw_parts(grapheme, grapheme_len as usize).to_vec() }
    } else {
        Vec::new()
    };
    let cell = Cell {
        grapheme: g,
        fg: to_color(fg),
        bg: to_color(bg),
        attrs,
        underline,
        wide,
    };
    if let Some(last) = capture.rows.last_mut() {
        if last.y == y {
            last.cells.push(cell);
            return;
        }
    }
    let mut cells = Vec::with_capacity(usize::from(capture.cols));
    cells.push(cell);
    capture.rows.push(Row { y, cells });
}

pub struct VtAnchor {
    raw: NonNull<c_void>,
    screen: u8,
}

// Safety: `VtAnchor` uniquely owns its Ghostty handle; moving ownership across
// threads is safe because it is never accessed concurrently (`!Sync`).
unsafe impl Send for VtAnchor {}

impl VtAnchor {
    pub fn screen(&self) -> u8 {
        self.screen
    }
    pub fn active_y(&self) -> i32 {
        unsafe { side2_vt_anchor_active_y(self.raw.as_ptr()) }
    }
}

impl Drop for VtAnchor {
    fn drop(&mut self) {
        unsafe { side2_vt_anchor_free(self.raw.as_ptr()) };
    }
}

pub struct VtTerminal {
    raw: NonNull<Side2Vt>,
    session_id: SessionId,
    cols: u16,
    rows: u16,
    generation: u64,
}

// Safety: `VtTerminal` uniquely owns its Ghostty terminal instance; moving
// ownership across threads is safe because it is never accessed concurrently (`!Sync`).
unsafe impl Send for VtTerminal {}

impl VtTerminal {
    pub fn new(session_id: SessionId, cols: u16, rows: u16) -> Result<Self, Problem> {
        if cols == 0
            || rows == 0
            || cols > 512
            || rows > 512
            || (cols as u32) * (rows as u32) > 32768
        {
            return Err(Problem::limit("invalid terminal dimensions"));
        }
        let ptr = unsafe { side2_vt_new(cols, rows) };
        let raw = NonNull::new(ptr).ok_or_else(|| Problem::io("ghostty_terminal_new failed"))?;
        Ok(Self {
            raw,
            session_id,
            cols,
            rows,
            generation: 0,
        })
    }

    pub fn set_callbacks(&mut self, cbs: VtCallbacks) {
        unsafe { side2_vt_set_callbacks(self.raw.as_ptr(), &cbs) };
    }

    pub fn write(&mut self, bytes: &[u8]) {
        if !bytes.is_empty() {
            unsafe { side2_vt_write(self.raw.as_ptr(), bytes.as_ptr(), bytes.len()) };
        }
    }

    pub fn release_render_hold(&mut self) {
        unsafe { side2_vt_release_render_hold(self.raw.as_ptr()) };
    }

    pub fn bracketed_paste_enabled(&self) -> bool {
        unsafe { side2_vt_bracketed_paste_enabled(self.raw.as_ptr()) }
    }

    pub fn active_screen(&self) -> u8 {
        unsafe { side2_vt_active_screen(self.raw.as_ptr()) }
    }

    pub fn track_cursor_anchor(&self) -> Option<VtAnchor> {
        let mut screen = 0u8;
        let ptr = unsafe { side2_vt_track_cursor_anchor(self.raw.as_ptr(), &mut screen) };
        NonNull::new(ptr).map(|raw| VtAnchor { raw, screen })
    }

    pub fn scrollback_rows(&self) -> usize {
        unsafe { side2_vt_scrollback_rows(self.raw.as_ptr()) }
    }

    pub fn read_history_row(&self, y: u32) -> Result<Row, Problem> {
        let mut capture = Capture {
            cols: self.cols,
            rows: Vec::with_capacity(1),
        };
        let rc = unsafe {
            side2_vt_read_history_row(
                self.raw.as_ptr(),
                y,
                collect_cell,
                (&mut capture as *mut Capture).cast::<c_void>(),
            )
        };
        if rc != 0 {
            return Err(Problem::io(format!("ghostty read_history_row failed: {rc}")));
        }
        Ok(capture.rows.into_iter().next().unwrap_or(Row {
            y,
            cells: Vec::new(),
        }))
    }

    pub fn resize(
        &mut self,
        cols: u16,
        rows: u16,
        cell_w_px: u16,
        cell_h_px: u16,
    ) -> Result<(), Problem> {
        let rc = unsafe { side2_vt_resize(self.raw.as_ptr(), cols, rows, cell_w_px, cell_h_px) };
        if rc != 0 {
            return Err(Problem::io(format!("ghostty_terminal_resize failed: {rc}")));
        }
        self.cols = cols;
        self.rows = rows;
        Ok(())
    }

    pub fn capture_raw(&mut self, full_override: bool) -> Result<(VtCaptureMeta, Vec<Row>), Problem> {
        let mut meta = VtCaptureMeta::default();
        let mut capture = Capture {
            cols: self.cols,
            rows: Vec::new(),
        };
        let rc = unsafe {
            side2_vt_capture(
                self.raw.as_ptr(),
                full_override,
                &mut meta,
                collect_cell,
                (&mut capture as *mut Capture).cast::<c_void>(),
            )
        };
        if rc != 0 {
            return Err(Problem::io(format!("ghostty capture failed: {rc}")));
        }
        Ok((meta, capture.rows))
    }

    pub fn capture(&mut self, force_full: bool) -> Result<TerminalFrame, Problem> {
        let full = force_full || self.generation == 0;
        let (meta, changed) = self.capture_raw(full)?;
        self.generation += 1;
        Ok(TerminalFrame {
            session_id: self.session_id,
            generation: Generation(self.generation),
            is_full_snapshot: full || meta.dirty == 2,
            cols: self.cols,
            rows: self.rows,
            active_screen: meta.active_screen,
            cursor: Cursor {
                x: meta.cursor_x,
                y: meta.cursor_y,
                visible: meta.cursor_visible != 0,
                style: meta.cursor_style,
            },
            changed,
        })
    }

    pub fn paste(&mut self, utf8: &[u8]) -> Result<(), Problem> {
        let rc = unsafe { side2_vt_paste(self.raw.as_ptr(), utf8.as_ptr(), utf8.len()) };
        if rc != 0 {
            return Err(Problem::io(format!("ghostty_terminal_paste failed: {rc}")));
        }
        Ok(())
    }

    pub fn encode_key(
        &mut self,
        key: u32,
        action: u8,
        mods: u16,
        utf8: &[u8],
    ) -> Result<Vec<u8>, Problem> {
        let mut buf = vec![0u8; 128];
        let mut out_len = 0usize;
        let rc = unsafe {
            side2_vt_encode_key(
                self.raw.as_ptr(),
                key,
                action,
                mods,
                utf8.as_ptr(),
                utf8.len(),
                buf.as_mut_ptr(),
                buf.len(),
                &mut out_len,
            )
        };
        if rc == 0 {
            buf.truncate(out_len);
            return Ok(buf);
        }
        if rc == -2 {
            return Err(Problem::invalid("invalid key event"));
        }
        if rc == 1 && out_len > buf.len() {
            buf.resize(out_len, 0);
            let rc2 = unsafe {
                side2_vt_encode_key(
                    self.raw.as_ptr(),
                    key,
                    action,
                    mods,
                    utf8.as_ptr(),
                    utf8.len(),
                    buf.as_mut_ptr(),
                    buf.len(),
                    &mut out_len,
                )
            };
            if rc2 == 0 {
                buf.truncate(out_len);
                return Ok(buf);
            }
        }
        Err(Problem::io(format!("ghostty key encode failed: {rc}")))
    }

    pub fn plain_text_row(frame: &TerminalFrame, y: u32) -> String {
        let Some(row) = frame.changed.iter().find(|r| r.y == y) else {
            return String::new();
        };
        let mut out = String::new();
        for c in &row.cells {
            if c.grapheme.is_empty() {
                out.push(' ');
            } else {
                for &cp in &c.grapheme {
                    if let Some(ch) = char::from_u32(cp) {
                        out.push(ch);
                    }
                }
            }
        }
        out.trim_end().to_string()
    }
}

impl Drop for VtTerminal {
    fn drop(&mut self) {
        unsafe { side2_vt_free(self.raw.as_ptr()) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ghostty_vt_renders_styled_text_and_packs_s2f2() {
        let mut vt = VtTerminal::new(SessionId(1), 80, 24).unwrap();
        vt.write(b"\x1b[1;38;2;18;52;86mHello Rust+Ghostty!\r\nLine 2");
        let frame = vt.capture(true).unwrap();
        assert_eq!(VtTerminal::plain_text_row(&frame, 0), "Hello Rust+Ghostty!");
        assert_eq!(VtTerminal::plain_text_row(&frame, 1), "Line 2");
        assert_eq!(frame.cursor.x, 6);
        assert_eq!(frame.cursor.y, 1);

        let first = &frame.changed[0].cells[0];
        assert_eq!(first.fg.tag, ColorTag::Rgb);
        assert_eq!((first.fg.r, first.fg.g, first.fg.b), (18, 52, 86));
        assert_eq!(first.attrs & side2_proto::ATTR_BOLD, side2_proto::ATTR_BOLD);

        let s2f2 = side2_proto::encode_s2f2_frame(&frame);
        assert_eq!(&s2f2[0..4], b"S2F2");

        let compact = side2_proto::pack_frame(&frame).unwrap();
        let unpacked = side2_proto::unpack_frame(&compact).unwrap();
        assert_eq!(unpacked, frame);
    }

    #[test]
    fn osc7501_and_agent_status_precedence() {
        let mut sc = Osc7501Scanner::default();
        let reps = sc.feed(
            SessionId(1),
            b"junk\x1b]7501;{\"state\":\"working\",\"detail\":\"Compiling\",\"seq\":2}\x07tail",
        );
        assert_eq!(reps.len(), 1);
        assert_eq!(reps[0].state, side2_proto::AgentState::Working);
        assert_eq!(reps[0].detail, "Compiling");
        assert_eq!(reps[0].seq, 2);

        let mut tr = AgentStatusTracker::new(SessionId(1));
        tr.set_identity("claude", "ext-1");
        tr.observe_screen(&["❯".into()]);
        assert_eq!(tr.status().state, side2_proto::AgentState::Idle);
        tr.observe_screen(&["Do you want to proceed? [y/n]".into()]);
        assert_eq!(tr.status().state, side2_proto::AgentState::Blocked);
        tr.apply_report(reps[0].clone());
        assert_eq!(tr.status().state, side2_proto::AgentState::Working);
        tr.set_alive(false);
        assert_eq!(tr.status().state, side2_proto::AgentState::Exited);
    }
}
