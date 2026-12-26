// Adapted from sts2-couch-coop takeStore.ts; copyright 2026 Tomás Fox, Apache-2.0.
//! Takes: their assembly from blocks, and the finished ones of the current bank set.
//!
//! A held take is never evicted while its bank set lasts, because the seat does not send again
//! what `have` listed. A take over either limit is therefore not held at all: it plays, is
//! never listed, and the seat sends it again at its next cue.
//!
//! The takes still being received have a limit of their own, on what has arrived. The take
//! that would pass it stops being assembled: its blocks still play, and it is not held.

use std::collections::HashMap;
use std::sync::Arc;

use crate::{
    require, Bankset, Block, BlockKind, KeyId, ProtocolError, Sha256Hex, FLAG_FIRST, FLAG_GAP,
    FLAG_LAST, FLAG_SILENT,
};

pub const TAKES_MAX: usize = 4096;
/// The PCM16 bytes the held takes may take up together.
pub const TAKES_MAX_BYTES: usize = 64 << 20;
/// The PCM16 bytes the takes still being received may take up together.
pub const TAKES_RECEIVING_MAX_BYTES: usize = 64 << 20;
const FRAME_BYTES: usize = 4;

/// A finished take: interleaved PCM16 stereo at [`crate::BLOCK_RATE`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Take {
    pub key_id: KeyId,
    /// The SHA-256 `take-ready` announced.
    pub hash: Sha256Hex,
    pub(crate) pcm: Arc<[i16]>,
}

impl Take {
    pub fn frames(&self) -> usize {
        self.pcm.len() / 2
    }

    pub fn pcm(&self) -> &[i16] {
        &self.pcm
    }
}

/// What `take-ready` completed.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Finished {
    /// The whole take, for the cues still waiting for it. None when it passed
    /// [`TAKES_RECEIVING_MAX_BYTES`]: its frames were let go, and those cues do not play.
    pub take: Option<Take>,
    /// False when there was no room: the take must not be listed in `have`.
    pub kept: bool,
}

#[derive(Debug)]
struct Assembly {
    key_id: KeyId,
    frames: u64,
    received: u64,
    next: u32,
    last: bool,
    /// None once the take passed the limit on takes being received.
    pcm: Option<Vec<i16>>,
}

impl Assembly {
    fn bytes(&self) -> usize {
        self.pcm.as_ref().map_or(0, |pcm| pcm.len() * 2)
    }
}

#[derive(Debug, Default)]
pub struct TakeStore {
    bankset: Option<Bankset>,
    takes: HashMap<KeyId, Take>,
    bytes: usize,
    streams: HashMap<u32, Assembly>,
    /// The bytes the streams hold.
    receiving: usize,
}

/// A block's frames as interleaved PCM16, a silent one's as zeros.
pub(crate) fn block_pcm(block: &Block) -> Arc<[i16]> {
    let samples = usize::from(block.header.frames) * 2;
    let payload = if block.header.flags & FLAG_SILENT != 0 {
        &[][..]
    } else {
        block.payload
    };
    payload
        .chunks_exact(2)
        .map(|pair| i16::from_le_bytes([pair[0], pair[1]]))
        .chain(std::iter::repeat(0))
        .take(samples)
        .collect()
}

impl TakeStore {
    /// Another bank set than the held takes' drops them and the takes being assembled.
    pub fn use_bankset(&mut self, bankset: Bankset) {
        if self.bankset == Some(bankset) {
            return;
        }
        self.bankset = Some(bankset);
        self.takes.clear();
        self.reset_streams();
        self.bytes = 0;
    }

    pub fn bankset(&self) -> Option<Bankset> {
        self.bankset
    }

    pub fn peek(&self, key_id: KeyId) -> Option<&Take> {
        self.takes.get(&key_id)
    }

    /// What `have` may list, in order.
    pub fn ids(&self) -> Vec<KeyId> {
        let mut ids: Vec<KeyId> = self.takes.keys().copied().collect();
        ids.sort_unstable();
        ids
    }

    pub fn len(&self) -> usize {
        self.takes.len()
    }

    pub fn is_empty(&self) -> bool {
        self.takes.is_empty()
    }

    /// The PCM16 bytes of the held takes.
    pub fn bytes(&self) -> usize {
        self.bytes
    }

    /// The PCM16 bytes of the takes being received.
    pub fn receiving_bytes(&self) -> usize {
        self.receiving
    }

    pub(crate) fn begin(
        &mut self,
        stream: u32,
        key_id: KeyId,
        frames: u32,
    ) -> Result<(), ProtocolError> {
        require(!self.streams.contains_key(&stream), "take-stream-open")?;
        self.streams.insert(
            stream,
            Assembly {
                key_id,
                frames: u64::from(frames),
                received: 0,
                next: 0,
                last: false,
                pcm: Some(Vec::new()),
            },
        );
        Ok(())
    }

    /// Returns the block's frames, to be played.
    pub(crate) fn append(&mut self, block: &Block) -> Result<Arc<[i16]>, ProtocolError> {
        let header = &block.header;
        require(header.kind == BlockKind::Take, "take-kind")?;
        let assembly = self
            .streams
            .get_mut(&header.stream)
            .ok_or(ProtocolError("take-unknown"))?;
        let received = assembly.received + u64::from(header.frames);
        require(!assembly.last, "take-ended")?;
        require(header.block == assembly.next, "take-order")?;
        require(
            (header.flags & FLAG_FIRST != 0) == (assembly.next == 0),
            "take-first",
        )?;
        require(header.flags & FLAG_GAP == 0, "take-gap")?;
        require(received <= assembly.frames, "take-length")?;
        let last = header.flags & FLAG_LAST != 0;
        require(last == (received == assembly.frames), "take-last")?;
        let pcm = block_pcm(block);
        if self.receiving + pcm.len() * 2 > TAKES_RECEIVING_MAX_BYTES {
            self.receiving -= assembly.bytes();
            assembly.pcm = None;
        } else if let Some(whole) = &mut assembly.pcm {
            whole.extend_from_slice(&pcm);
            self.receiving += pcm.len() * 2;
        }
        assembly.received = received;
        assembly.next = assembly.next.wrapping_add(1);
        assembly.last = last;
        Ok(pcm)
    }

    pub(crate) fn finish(
        &mut self,
        stream: u32,
        key_id: KeyId,
        hash: Sha256Hex,
    ) -> Result<Finished, ProtocolError> {
        require(
            self.streams
                .get(&stream)
                .is_some_and(|a| a.last && a.key_id == key_id),
            "take-ready",
        )?;
        let assembly = self
            .streams
            .remove(&stream)
            .ok_or(ProtocolError("take-ready"))?;
        self.receiving -= assembly.bytes();
        let Some(pcm) = assembly.pcm else {
            return Ok(Finished {
                take: None,
                kept: false,
            });
        };
        let take = Take {
            key_id,
            hash,
            pcm: pcm.into(),
        };
        let replaced = self
            .takes
            .get(&key_id)
            .map_or(0, |held| held.frames() * FRAME_BYTES);
        let bytes = self.bytes - replaced + take.frames() * FRAME_BYTES;
        let room = self.takes.contains_key(&key_id) || self.takes.len() < TAKES_MAX;
        let kept = room && bytes <= TAKES_MAX_BYTES;
        if kept {
            self.bytes = bytes;
            self.takes.insert(key_id, take.clone());
        }
        Ok(Finished {
            take: Some(take),
            kept,
        })
    }

    pub(crate) fn abort(&mut self, stream: u32) {
        if let Some(assembly) = self.streams.remove(&stream) {
            self.receiving -= assembly.bytes();
        }
    }

    pub(crate) fn reset_streams(&mut self) {
        self.streams.clear();
        self.receiving = 0;
    }
}
