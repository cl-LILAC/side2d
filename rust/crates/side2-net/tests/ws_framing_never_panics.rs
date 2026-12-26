//! The WebSocket listener parses bytes from the network before any caller
//! is identified. Whatever arrives, the parsers return a value or an
//! error: the release build aborts on panic.

use side2_net::ws_framing::*;

struct Rng(u64);

impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
    fn below(&mut self, n: usize) -> usize {
        (self.next() % n as u64) as usize
    }
}

fn masked_frame(opcode: u8, payload: &[u8]) -> Vec<u8> {
    let mut out = vec![0x80 | opcode];
    let n = payload.len();
    if n < 126 {
        out.push(0x80 | n as u8);
    } else if n < 65536 {
        out.push(0x80 | 126);
        out.extend_from_slice(&(n as u16).to_be_bytes());
    } else {
        out.push(0x80 | 127);
        out.extend_from_slice(&(n as u64).to_be_bytes());
    }
    let mask = [0x11, 0x22, 0x33, 0x44];
    out.extend_from_slice(&mask);
    out.extend(payload.iter().enumerate().map(|(i, b)| b ^ mask[i % 4]));
    out
}

#[test]
fn a_masked_frame_round_trips() {
    for len in [0usize, 1, 125, 126, 127, 65535, 65536, 70000] {
        let payload: Vec<u8> = (0..len).map(|i| i as u8).collect();
        let bytes = masked_frame(WS_OP_BINARY, &payload);
        let (frame, used) = decode_ws_client_frame(&bytes).unwrap().unwrap();
        assert_eq!(used, bytes.len());
        assert!(frame.fin);
        assert_eq!(frame.opcode, WS_OP_BINARY);
        assert_eq!(frame.payload, payload);
        // Every prefix is "need more", never a frame and never a panic.
        for cut in [0, 1, 2, 3, bytes.len() / 2, bytes.len() - 1] {
            if cut < bytes.len() {
                assert!(matches!(decode_ws_client_frame(&bytes[..cut]), Ok(None)));
            }
        }
    }
}

#[test]
fn a_frame_larger_than_the_limit_is_refused_from_its_header() {
    // The header alone claims the size. No payload follows, and none may
    // be waited for or reserved.
    let mut header = vec![0x82, 0x80 | 127];
    header.extend_from_slice(&u64::MAX.to_be_bytes());
    header.extend_from_slice(&[0; 4]);
    assert!(decode_ws_client_frame(&header).is_err());

    let mut header = vec![0x82, 0x80 | 127];
    header.extend_from_slice(&((MAX_WS_FRAME_BYTES as u64) + 1).to_be_bytes());
    header.extend_from_slice(&[0; 4]);
    assert!(decode_ws_client_frame(&header).is_err());
}

#[test]
fn random_and_damaged_frames() {
    let mut rng = Rng(0x1234_5678_9abc_def1);
    for _ in 0..200_000 {
        let len = rng.below(40);
        let bytes: Vec<u8> = (0..len).map(|_| rng.next() as u8).collect();
        let _ = decode_ws_client_frame(&bytes);
    }
    let good = masked_frame(WS_OP_TEXT, b"{\"type\":\"request\",\"id\":\"1\",\"method\":\"ping\"}");
    for _ in 0..50_000 {
        let mut bad = good.clone();
        for _ in 0..1 + rng.below(3) {
            let at = rng.below(bad.len());
            bad[at] ^= 1 << rng.below(8);
        }
        bad.truncate(1 + rng.below(bad.len()));
        let _ = decode_ws_client_frame(&bad);
    }
}

#[test]
fn http_upgrade_parser() {
    let good = b"GET /v2 HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    let (req, used) = parse_http_upgrade(good).unwrap().unwrap();
    assert_eq!(used, good.len());
    assert_eq!(req.path, "/v2");
    assert_eq!(req.headers.get("upgrade").map(String::as_str), Some("websocket"));

    // An unfinished header waits, up to the limit and no further.
    assert!(matches!(parse_http_upgrade(&good[..good.len() - 2]), Ok(None)));
    let endless = vec![b'a'; MAX_WS_HEADER_BYTES + 1];
    assert!(parse_http_upgrade(&endless).is_err());

    let mut rng = Rng(0x0bad_cafe_0bad_cafe);
    for _ in 0..50_000 {
        let mut bad = good.to_vec();
        for _ in 0..1 + rng.below(4) {
            let at = rng.below(bad.len());
            bad[at] = rng.next() as u8;
        }
        let _ = parse_http_upgrade(&bad);
    }
    for _ in 0..50_000 {
        let len = rng.below(64);
        let mut bytes: Vec<u8> = (0..len).map(|_| rng.next() as u8).collect();
        bytes.extend_from_slice(b"\r\n\r\n");
        let _ = parse_http_upgrade(&bytes);
    }
}
