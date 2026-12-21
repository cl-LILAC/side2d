//! Safe Rust wrapper around statically linked `libghostty-vt.a`.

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
struct Side2VtColor {
    tag: u8,
    index: u8,
    r: u8,
    g: u8,
    b: u8,
}

#[repr(C)]
#[derive(Default)]
struct Side2CaptureMeta {
    dirty: u8,
    active_screen: u8,
    cursor_x: u16,
    cursor_y: u16,
    cursor_visible: u8,
    cursor_style: u8,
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
    fn side2_vt_free(s: *mut Side2Vt);
    fn side2_vt_write(s: *mut Side2Vt, bytes: *const u8, len: usize);
    fn side2_vt_resize(
        s: *mut Side2Vt,
        cols: u16,
        rows: u16,
        cell_w_px: u16,
        cell_h_px: u16,
    ) -> i32;
    fn side2_vt_capture(
        s: *mut Side2Vt,
        full_override: bool,
        meta_out: *mut Side2CaptureMeta,
        cb: Side2CellCb,
        ctx: *mut c_void,
    ) -> i32;
    fn side2_vt_encode_key(
        s: *mut Side2Vt,
        key: u32,
        action: u8,
        mods: u16,
        unshifted_cp: u32,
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
    let rows = unsafe { &mut *(ctx as *mut Vec<Row>) };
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
    if let Some(last) = rows.last_mut() {
        if last.y == y {
            last.cells.push(cell);
            return;
        }
    }
    rows.push(Row {
        y,
        cells: vec![cell],
    });
}

pub struct VtTerminal {
    raw: NonNull<Side2Vt>,
    session_id: SessionId,
    cols: u16,
    rows: u16,
    generation: u64,
}

impl VtTerminal {
    pub fn new(session_id: SessionId, cols: u16, rows: u16) -> Result<Self, Problem> {
        if cols == 0 || rows == 0 || cols > 512 || rows > 512 || (cols as u32) * (rows as u32) > 32768 {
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

    pub fn write(&mut self, bytes: &[u8]) {
        if !bytes.is_empty() {
            unsafe { side2_vt_write(self.raw.as_ptr(), bytes.as_ptr(), bytes.len()) };
        }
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

    pub fn capture(&mut self, force_full: bool) -> Result<TerminalFrame, Problem> {
        let mut meta = Side2CaptureMeta::default();
        let mut changed: Vec<Row> = Vec::new();
        let full = force_full || self.generation == 0;
        let rc = unsafe {
            side2_vt_capture(
                self.raw.as_ptr(),
                full,
                &mut meta,
                collect_cell,
                (&mut changed as *mut Vec<Row>).cast::<c_void>(),
            )
        };
        if rc != 0 {
            return Err(Problem::io(format!("ghostty capture failed: {rc}")));
        }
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

    pub fn encode_key(
        &mut self,
        key: u32,
        action: u8,
        mods: u16,
        unshifted_cp: u32,
        utf8: &[u8],
    ) -> Result<Vec<u8>, Problem> {
        let mut buf = vec![0u8; 64];
        let mut out_len = 0usize;
        let rc = unsafe {
            side2_vt_encode_key(
                self.raw.as_ptr(),
                key,
                action,
                mods,
                unshifted_cp,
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
        if rc == 1 && out_len > buf.len() {
            buf.resize(out_len, 0);
            let rc2 = unsafe {
                side2_vt_encode_key(
                    self.raw.as_ptr(),
                    key,
                    action,
                    mods,
                    unshifted_cp,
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
}
