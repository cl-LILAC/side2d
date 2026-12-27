//! Binary wire protocol codec, WireCap negotiation flags, CompactTerminalFrame
//! packing, S2F2 WebSocket binary framing, and Prompt V1/V2 conversions.
//!
//! Matches C++ `shared/protocol.{hpp,cpp}` and `tests/wire_golden.cpp` byte-for-byte.

pub mod compact;
pub mod types;

pub use compact::*;
pub use types::*;

use thiserror::Error;

pub const PROTOCOL_VERSION: u16 = 1;
pub const FOLD_SERVER_REVISION: u16 = 2;
pub const TRANSCRIPT_SERVER_REVISION: u16 = 3;
pub const CONFIG_SERVER_REVISION: u16 = 4;
pub const WIRE_V5_SERVER_REVISION: u16 = 5;
pub const IMAGE_FETCH_SERVER_REVISION: u16 = 6;
pub const TERMINAL_RENAME_SERVER_REVISION: u16 = 7;
pub const LIFECYCLE_SERVER_REVISION: u16 = 8;

pub const MAX_FRAME: usize = 16 * 1024 * 1024;
const MAX_VEC_ELEMS: u32 = 1_000_000;

pub const WIRE_CAP_NONE: u64 = 0;
pub const WIRE_CAP_COMPACT_FRAMES: u64 = 1 << 0;
pub const WIRE_CAP_EVENT_REPLAY: u64 = 1 << 1;
pub const WIRE_CAP_TRANSCRIPT_PUSH: u64 = 1 << 2;
pub const WIRE_CAP_FLEET_MESH: u64 = 1 << 3;
pub const WIRE_CAP_HEARTBEAT: u64 = 1 << 4;
pub const WIRE_CAP_IMAGE_FETCH: u64 = 1 << 5;
pub const WIRE_CAP_TERMINAL_RENAME: u64 = 1 << 6;
pub const WIRE_CAP_LIFECYCLE_EVENTS: u64 = 1 << 7;
pub const WIRE_CAP_TAB_UPDATE_IF_REVISION: u64 = 1 << 8;
pub const WIRE_CAP_TERMINAL_SEND_SIGNAL: u64 = 1 << 9;
pub const WIRE_CAP_WORKSPACE_EDITS: u64 = 1 << 10;
pub const WIRE_CAP_IMAGE_UPLOAD: u64 = 1 << 11;
pub const WIRE_CAP_AGENT_V1: u64 = 1 << 12;
pub const WIRE_CAP_AGENT_SUBMIT: u64 = 1 << 13;
pub const WIRE_CAP_AGENT_PROMPT_V2: u64 = 1 << 14;
pub const WIRE_CAP_PROMPT_V2: u64 = 1 << 15;
/// Peer honors MCP workspace launch options and non-terminating closes.
pub const WIRE_CAP_MCP_WORKSPACE: u64 = 1 << 16;
/// Receive transcript data blocks before the matching TranscriptUpdate.
pub const WIRE_CAP_TRANSCRIPT_BLOCKS: u64 = 1 << 17;
/// Holder supports guarded `agent.message` submission under `side2d exec-shell -- <agent>`.
pub const WIRE_CAP_AGENT_EXEC_SHELL_SUBMIT: u64 = 1 << 18;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Default)]
#[repr(u8)]
pub enum ErrorCode {
    #[default]
    Invalid = 0,
    Version = 1,
    Missing = 2,
    RevisionConflict = 3,
    Limit = 4,
    Io = 5,
}

impl TryFrom<u8> for ErrorCode {
    type Error = Problem;
    fn try_from(v: u8) -> Result<Self, Self::Error> {
        match v {
            0 => Ok(Self::Invalid),
            1 => Ok(Self::Version),
            2 => Ok(Self::Missing),
            3 => Ok(Self::RevisionConflict),
            4 => Ok(Self::Limit),
            5 => Ok(Self::Io),
            _ => Err(Problem::invalid("invalid ErrorCode")),
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq, Error)]
#[error("{message}")]
pub struct Problem {
    pub code: ErrorCode,
    pub message: String,
}

impl Problem {
    pub fn new(code: ErrorCode, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
        }
    }
    pub fn invalid(msg: impl Into<String>) -> Self {
        Self::new(ErrorCode::Invalid, msg)
    }
    pub fn limit(msg: impl Into<String>) -> Self {
        Self::new(ErrorCode::Limit, msg)
    }
    pub fn io(msg: impl Into<String>) -> Self {
        Self::new(ErrorCode::Io, msg)
    }
    pub fn missing(msg: impl Into<String>) -> Self {
        Self::new(ErrorCode::Missing, msg)
    }
}

pub type WireResult<T> = Result<T, Problem>;

pub struct Writer {
    pub out: Vec<u8>,
}

impl Writer {
    pub fn new() -> Self {
        Self { out: Vec::new() }
    }

    pub fn room(&self, n: usize) -> WireResult<()> {
        if n > MAX_FRAME + 4 - self.out.len() {
            return Err(Problem::limit("IPC payload too large"));
        }
        Ok(())
    }

    pub fn put_u8(&mut self, v: u8) -> WireResult<()> {
        self.room(1)?;
        self.out.push(v);
        Ok(())
    }

    pub fn put_bool(&mut self, v: bool) -> WireResult<()> {
        self.put_u8(u8::from(v))
    }

    pub fn put_u16(&mut self, v: u16) -> WireResult<()> {
        self.room(2)?;
        self.out.extend_from_slice(&v.to_be_bytes());
        Ok(())
    }

    pub fn put_u32(&mut self, v: u32) -> WireResult<()> {
        self.room(4)?;
        self.out.extend_from_slice(&v.to_be_bytes());
        Ok(())
    }

    pub fn put_i32(&mut self, v: i32) -> WireResult<()> {
        self.room(4)?;
        self.out.extend_from_slice(&v.to_be_bytes());
        Ok(())
    }

    pub fn put_u64(&mut self, v: u64) -> WireResult<()> {
        self.room(8)?;
        self.out.extend_from_slice(&v.to_be_bytes());
        Ok(())
    }

    pub fn put_bytes(&mut self, bytes: &[u8]) -> WireResult<()> {
        if bytes.len() > MAX_FRAME {
            return Err(Problem::limit("field too large"));
        }
        self.put_u32(bytes.len() as u32)?;
        self.room(bytes.len())?;
        self.out.extend_from_slice(bytes);
        Ok(())
    }

    pub fn put_str(&mut self, s: &str) -> WireResult<()> {
        self.put_bytes(s.as_bytes())
    }

    pub fn put<T: WireEncode>(&mut self, v: &T) -> WireResult<()> {
        v.wire_encode(self)
    }
}

impl Default for Writer {
    fn default() -> Self {
        Self::new()
    }
}

pub struct Reader<'a> {
    pub input: &'a [u8],
}

impl<'a> Reader<'a> {
    pub fn new(input: &'a [u8]) -> Self {
        Self { input }
    }

    fn take(&mut self, n: usize) -> WireResult<&'a [u8]> {
        if self.input.len() < n {
            return Err(Problem::invalid("malformed IPC payload"));
        }
        let (head, tail) = self.input.split_at(n);
        self.input = tail;
        Ok(head)
    }

    pub fn get_u8(&mut self) -> WireResult<u8> {
        Ok(self.take(1)?[0])
    }

    pub fn get_bool(&mut self) -> WireResult<bool> {
        match self.get_u8()? {
            0 => Ok(false),
            1 => Ok(true),
            _ => Err(Problem::invalid("malformed IPC payload")),
        }
    }

    pub fn get_u16(&mut self) -> WireResult<u16> {
        let b = self.take(2)?;
        Ok(u16::from_be_bytes([b[0], b[1]]))
    }

    pub fn get_u32(&mut self) -> WireResult<u32> {
        let b = self.take(4)?;
        Ok(u32::from_be_bytes([b[0], b[1], b[2], b[3]]))
    }

    pub fn get_i32(&mut self) -> WireResult<i32> {
        let b = self.take(4)?;
        Ok(i32::from_be_bytes([b[0], b[1], b[2], b[3]]))
    }

    pub fn get_u64(&mut self) -> WireResult<u64> {
        let b = self.take(8)?;
        Ok(u64::from_be_bytes([
            b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
        ]))
    }

    pub fn get_bytes(&mut self) -> WireResult<Vec<u8>> {
        let n = self.get_u32()? as usize;
        Ok(self.take(n)?.to_vec())
    }

    pub fn get_str(&mut self) -> WireResult<String> {
        let bytes = self.get_bytes()?;
        String::from_utf8(bytes).map_err(|_| Problem::invalid("invalid UTF-8 in wire string"))
    }

    pub fn get<T: WireDecode>(&mut self) -> WireResult<T> {
        T::wire_decode(self)
    }
}

pub trait WireEncode {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()>;
}

pub trait WireDecode: Sized {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self>;
}

impl WireEncode for bool {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        w.put_bool(*self)
    }
}
impl WireDecode for bool {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        r.get_bool()
    }
}

impl WireEncode for u8 {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        w.put_u8(*self)
    }
}
impl WireDecode for u8 {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        r.get_u8()
    }
}

impl WireEncode for u16 {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        w.put_u16(*self)
    }
}
impl WireDecode for u16 {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        r.get_u16()
    }
}

impl WireEncode for u32 {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        w.put_u32(*self)
    }
}
impl WireDecode for u32 {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        r.get_u32()
    }
}

impl WireEncode for i32 {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        w.put_i32(*self)
    }
}
impl WireDecode for i32 {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        r.get_i32()
    }
}

impl WireEncode for u64 {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        w.put_u64(*self)
    }
}
impl WireDecode for u64 {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        r.get_u64()
    }
}

impl WireEncode for String {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        w.put_str(self)
    }
}
impl WireDecode for String {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        r.get_str()
    }
}

/// Raw byte-string wire wrapper matching C++ `std::string` for binary payloads.
#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct WireBytes(pub Vec<u8>);

impl From<Vec<u8>> for WireBytes {
    fn from(v: Vec<u8>) -> Self {
        Self(v)
    }
}
impl From<&[u8]> for WireBytes {
    fn from(v: &[u8]) -> Self {
        Self(v.to_vec())
    }
}
impl From<&str> for WireBytes {
    fn from(s: &str) -> Self {
        Self(s.as_bytes().to_vec())
    }
}

impl WireEncode for WireBytes {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        w.put_bytes(&self.0)
    }
}
impl WireDecode for WireBytes {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        Ok(Self(r.get_bytes()?))
    }
}

impl WireEncode for ErrorCode {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        w.put_u8(*self as u8)
    }
}
impl WireDecode for ErrorCode {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        ErrorCode::try_from(r.get_u8()?)
    }
}

impl<T: WireEncode> WireEncode for Option<T> {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        match self {
            Some(v) => {
                w.put_bool(true)?;
                v.wire_encode(w)
            }
            None => w.put_bool(false),
        }
    }
}
impl<T: WireDecode> WireDecode for Option<T> {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        if r.get_bool()? {
            Ok(Some(T::wire_decode(r)?))
        } else {
            Ok(None)
        }
    }
}

impl<T: WireEncode> WireEncode for Vec<T> {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        if self.len() > MAX_FRAME {
            return Err(Problem::limit("field too large"));
        }
        w.put_u32(self.len() as u32)?;
        for item in self {
            item.wire_encode(w)?;
        }
        Ok(())
    }
}
impl<T: WireDecode> WireDecode for Vec<T> {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        let n = r.get_u32()?;
        if (n as usize) > r.input.len() || n > MAX_VEC_ELEMS {
            return Err(Problem::invalid("malformed IPC payload"));
        }
        let mut out = Vec::with_capacity((n as usize).min(4096));
        for _ in 0..n {
            out.push(T::wire_decode(r)?);
        }
        Ok(out)
    }
}

pub fn encode(packet: &Packet) -> WireResult<Vec<u8>> {
    encode_message(packet.request_id, &packet.message)
}

/// Encode a message the caller does not own, without cloning it into a
/// `Packet`.
pub fn encode_message(request_id: RequestId, message: &Message) -> WireResult<Vec<u8>> {
    let mut w = Writer::new();
    w.put_u32(0)?;
    w.put_u16(message.opcode())?;
    w.put(&request_id)?;
    message.encode_body(&mut w)?;
    let n = (w.out.len() - 4) as u32;
    w.out[0..4].copy_from_slice(&n.to_be_bytes());
    Ok(w.out)
}

pub fn payload_size(prefix: &[u8]) -> WireResult<u32> {
    let mut r = Reader::new(prefix);
    let n = r.get_u32()?;
    if n < 10 || (n as usize) > MAX_FRAME {
        return Err(Problem::limit("invalid frame length"));
    }
    Ok(n)
}

pub fn decode(payload: &[u8]) -> WireResult<Packet> {
    if payload.len() > MAX_FRAME {
        return Err(Problem::invalid("malformed IPC payload"));
    }
    let mut r = Reader::new(payload);
    let op = r.get_u16()?;
    let request_id = r.get::<RequestId>()?;
    let message = Message::decode_body(op, &mut r)?;
    if !r.input.is_empty() {
        return Err(Problem::invalid("malformed IPC payload"));
    }
    Ok(Packet {
        request_id,
        message,
    })
}

pub fn valid_utf8(bytes: &[u8]) -> bool {
    std::str::from_utf8(bytes).is_ok()
}
