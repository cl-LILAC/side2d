//! The decoder reads bytes from other processes and other hosts. Whatever
//! they send, it must return a value or an error: the release build aborts
//! on panic, so a panic here is a remote crash of the daemon.

use side2_proto::*;

/// Small deterministic generator, so a failure can be reproduced.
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

fn payload(opcode: u16, body: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(10 + body.len());
    out.extend_from_slice(&opcode.to_be_bytes());
    out.extend_from_slice(&7u64.to_be_bytes());
    out.extend_from_slice(body);
    out
}

#[test]
fn random_bodies_for_every_opcode() {
    let mut rng = Rng(0x5eed_1234_abcd_ef01);
    for opcode in 0u16..=600 {
        for _ in 0..200 {
            let len = rng.below(96);
            let body: Vec<u8> = (0..len).map(|_| rng.next() as u8).collect();
            let _ = decode(&payload(opcode, &body));
        }
    }
}

/// Counts and lengths at their largest, at every offset, are how a decoder
/// is led to reserve memory it was never sent.
#[test]
fn huge_lengths_do_not_reserve_memory() {
    let mut rng = Rng(0x0dd_ba11_0dd_ba11);
    for opcode in 0u16..=600 {
        for trial in 0..40 {
            let len = 8 + rng.below(64);
            let mut body: Vec<u8> = (0..len).map(|_| rng.next() as u8 & 1).collect();
            let at = rng.below(len - 3);
            let fill = if trial % 2 == 0 { 0xff } else { 0x7f };
            body[at..at + 4].fill(fill);
            let _ = decode(&payload(opcode, &body));
        }
    }
}

#[test]
fn damaged_valid_packets() {
    let samples = [
        Message::Hello(Hello {
            version: PROTOCOL_VERSION,
            client_name: "robustness".into(),
        }),
        Message::TerminalList(Default::default()),
        Message::WorkspaceGet(Default::default()),
        Message::Ping(Default::default()),
        Message::ErrorResponse(ErrorResponse {
            code: ErrorCode::Io,
            message: "a message of some length, to give the mutations room".into(),
        }),
    ];
    let mut rng = Rng(0xfeed_face_cafe_beef);
    for message in samples {
        let whole = encode(&Packet {
            request_id: RequestId(9),
            message,
        })
        .unwrap();
        let good = &whole[4..];
        assert!(decode(good).is_ok());
        // Every truncation.
        for cut in 0..good.len() {
            let _ = decode(&good[..cut]);
        }
        // Flipped bits, and bytes appended.
        for _ in 0..2000 {
            let mut bad = good.to_vec();
            for _ in 0..1 + rng.below(3) {
                let at = rng.below(bad.len());
                bad[at] ^= 1 << rng.below(8);
            }
            if rng.below(4) == 0 {
                bad.extend((0..rng.below(16)).map(|_| rng.next() as u8));
            }
            let _ = decode(&bad);
        }
    }
}

#[test]
fn length_prefix_is_bounded() {
    assert!(payload_size(&[0xff, 0xff, 0xff, 0xff]).is_err());
    assert!(payload_size(&[0, 0]).is_err());
}
