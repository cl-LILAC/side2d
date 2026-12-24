//! Negotiated mesh transfer. Keep at most one partial transcript on each
//! connection. Other traffic can pass between blocks, but all transcript
//! packets stay in order, including the initial watch and subsequent deltas.

use flate2::{Compress, Compression, Decompress, FlushCompress, FlushDecompress, Status};
use side2_core::MAX_CHUNK_BYTES;
use side2_proto::{Message, Packet, RequestId, TranscriptBlock, TranscriptUpdate};
use std::collections::VecDeque;

// Fixed in the protocol. At 3 Mbit/s an incompressible block occupies the
// connection for ~175 ms. Small updates retain their original framing.
const BLOCK_BYTES: usize = 64 * 1024;
const MIN_BYTES: usize = 16 * 1024;

#[derive(Default)]
pub(crate) struct TranscriptQueue {
    pending: VecDeque<(RequestId, TranscriptUpdate, usize)>,
    bytes: usize,
}

impl TranscriptQueue {
    pub(crate) fn is_empty(&self) -> bool {
        self.pending.is_empty()
    }

    pub(crate) fn bytes(&self) -> usize {
        self.bytes
    }

    // Charge retained uncompressed bytes until the update leaves the queue.
    fn weight(update: &TranscriptUpdate) -> usize {
        update.data.0.len() + update.path.len() + std::mem::size_of::<TranscriptUpdate>() + 32
    }

    pub(crate) fn push(
        &mut self,
        id: RequestId,
        update: TranscriptUpdate,
        available: usize,
    ) -> bool {
        let weight = Self::weight(&update);
        if weight > available || update.data.0.len() > MAX_CHUNK_BYTES as usize {
            return false;
        }
        self.bytes += weight;
        self.pending.push_back((id, update, 0));
        true
    }

    /// Compress at most one block per writable event, never an entire backlog.
    pub(crate) fn next_packet(&mut self) -> Option<Packet> {
        let (id, update, offset) = self.pending.front_mut()?;
        let data = &update.data.0;
        if data.len() >= MIN_BYTES && *offset < data.len() {
            let start = *offset;
            *offset = (start + BLOCK_BYTES).min(data.len());
            let raw = &data[start..*offset];
            let mut packed = vec![0; raw.len()];
            let mut codec = Compress::new(Compression::fast(), true);
            if matches!(
                codec.compress(raw, &mut packed, FlushCompress::Finish),
                Ok(Status::StreamEnd)
            ) && codec.total_in() == raw.len() as u64
                && codec.total_out() < raw.len() as u64
            {
                packed.truncate(codec.total_out() as usize);
            } else {
                packed.copy_from_slice(raw);
            }
            return Some(Packet {
                request_id: *id,
                message: Message::TranscriptBlock(TranscriptBlock {
                    offset: start as u32,
                    size: data.len() as u32,
                    data: packed.into(),
                }),
            });
        }
        let (request_id, mut update, offset) = self.pending.pop_front()?;
        self.bytes -= Self::weight(&update);
        if offset != 0 {
            update.data.0.clear();
        }
        Some(Packet {
            request_id,
            message: Message::TranscriptUpdate(update),
        })
    }
}

#[derive(Default)]
pub(crate) struct TranscriptReceiver {
    partial: Option<(RequestId, usize, Vec<u8>)>,
}

impl TranscriptReceiver {
    /// Never route an incomplete packet or expose the extension to downstream
    /// clients. Offsets, chunk size and the exact compressed input are checked
    /// before the ordinary TranscriptUpdate reaches the parser.
    pub(crate) fn accept(
        &mut self,
        mut pkt: Packet,
        negotiated: bool,
    ) -> Result<Option<Packet>, &'static str> {
        const INVALID: &str = "malformed transcript block";
        match &mut pkt.message {
            Message::TranscriptBlock(b) => {
                let total = b.size as usize;
                if !negotiated || total == 0 || total > MAX_CHUNK_BYTES as usize {
                    return Err(INVALID);
                }
                let (id, size, data) = self
                    .partial
                    .get_or_insert_with(|| (pkt.request_id, total, Vec::new()));
                let pos = data.len();
                if *id != pkt.request_id
                    || *size != total
                    || pos != b.offset as usize
                    || pos >= total
                {
                    return Err(INVALID);
                }
                let len = BLOCK_BYTES.min(total - pos);
                let packed = &b.data.0;
                if packed.len() == len {
                    data.extend_from_slice(packed);
                } else if !packed.is_empty() && packed.len() < len {
                    let mut codec = Decompress::new(true);
                    // One extra byte distinguishes exact completion from a
                    // decoder that stopped because its output filled up.
                    data.resize(pos + len + 1, 0);
                    if !matches!(
                        codec.decompress(packed, &mut data[pos..], FlushDecompress::Finish),
                        Ok(Status::StreamEnd)
                    ) || codec.total_in() != packed.len() as u64
                        || codec.total_out() != len as u64
                    {
                        return Err(INVALID);
                    }
                    data.truncate(pos + len);
                } else {
                    return Err(INVALID);
                }
                return Ok(None);
            }
            Message::TranscriptUpdate(u) => {
                if let Some((id, size, data)) = self.partial.take() {
                    if id != pkt.request_id || data.len() != size || !u.data.0.is_empty() {
                        return Err(INVALID);
                    }
                    u.data.0 = data;
                }
            }
            _ => {}
        }
        Ok(Some(pkt))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use side2_proto::{decode, encode, Ping};

    fn update(data: Vec<u8>) -> TranscriptUpdate {
        TranscriptUpdate {
            path: "test".into(),
            file_size: data.len() as u64 + 75,
            next_offset: data.len() as u64 + 75,
            truncated: true,
            data: data.into(),
        }
    }

    fn transfer(input: Vec<u8>) -> Vec<Packet> {
        let mut q = TranscriptQueue::default();
        assert!(!q.push(RequestId(7), update(input.clone()), input.len()));
        assert!(q.is_empty());
        assert!(q.push(RequestId(7), update(input), usize::MAX));
        let mut packets = Vec::new();
        while let Some(p) = q.next_packet() {
            let frame = encode(&p).unwrap();
            assert!(frame.len() <= BLOCK_BYTES + 64);
            packets.push(decode(&frame[4..]).unwrap());
        }
        assert_eq!(q.bytes(), 0);
        packets
    }

    #[test]
    fn large_and_small_updates_preserve_bytes_offsets_and_framing() {
        use rand::{RngCore, SeedableRng};
        let mut noise = vec![0; MAX_CHUNK_BYTES as usize];
        rand::rngs::StdRng::seed_from_u64(42).fill_bytes(&mut noise);
        for input in [
            Vec::new(),
            vec![7; MIN_BYTES - 1],
            vec![1; MIN_BYTES],
            vec![2; BLOCK_BYTES * 2 + 1],
            noise,
        ] {
            let mut rx = TranscriptReceiver::default();
            let mut packets = transfer(input.clone());
            let last = packets.pop().unwrap();
            assert_eq!(packets.is_empty(), input.len() < MIN_BYTES);
            for p in packets {
                assert!(rx.accept(p, true).unwrap().is_none());
                let ping = Packet {
                    request_id: RequestId(11),
                    message: Message::Ping(Ping::default()),
                };
                assert_eq!(rx.accept(ping.clone(), true).unwrap(), Some(ping));
            }
            let whole = rx.accept(last, true).unwrap().unwrap();
            assert_eq!(whole.request_id, RequestId(7));
            assert_eq!(whole.message, Message::TranscriptUpdate(update(input)));
        }
    }

    #[test]
    fn reject_unnegotiated_invalid_and_cross_request_blocks() {
        let packets = transfer(vec![b'x'; BLOCK_BYTES * 2]);
        let first = packets[0].clone();
        assert!(encode(&first).unwrap().len() < 1024);
        assert!(TranscriptReceiver::default()
            .accept(first.clone(), false)
            .is_err());
        let corrupt = |mut p: Packet, change: fn(&mut TranscriptBlock)| {
            let Message::TranscriptBlock(ref mut b) = p.message else {
                panic!()
            };
            change(b);
            assert!(TranscriptReceiver::default().accept(p, true).is_err());
        };
        corrupt(first.clone(), |b| b.size = MAX_CHUNK_BYTES + 1);
        corrupt(first.clone(), |b| b.size = 4096);
        corrupt(first.clone(), |b| b.offset = 1);
        corrupt(first.clone(), |b| b.data.0.push(1));
        corrupt(first.clone(), |b| {
            b.data.0.pop();
        });
        corrupt(first.clone(), |b| b.data.0.resize(BLOCK_BYTES + 1, 0));
        for next in [
            first.clone(),
            packets[2].clone(),
            Packet {
                request_id: RequestId(9),
                ..packets[1].clone()
            },
        ] {
            let mut rx = TranscriptReceiver::default();
            assert!(rx.accept(first.clone(), true).unwrap().is_none());
            assert!(rx.accept(next, true).is_err());
        }
    }
}
