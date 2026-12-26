//! The binary block, host to client.

use crate::{require, ProtocolError};

pub const BLOCK_HEADER_BYTES: usize = 48;
/// The only rate a block may carry.
pub const BLOCK_RATE: u32 = 48_000;
/// `lane_block_frames` of `track-ready`.
pub const LANE_BLOCK_FRAMES: u16 = 512;
pub const TAKE_MAX_FRAMES: u16 = 2048;

pub const FLAG_FIRST: u8 = 1;
pub const FLAG_LAST: u8 = 2;
/// No payload: the frames are zeros.
pub const FLAG_SILENT: u8 = 4;
/// Earlier blocks of this stream were dropped.
pub const FLAG_GAP: u8 = 8;

const MAGIC: [u8; 2] = *b"GA";
const VERSION: u8 = 1;
const PCM16: u8 = 0;
const CHANNELS: u8 = 2;
const FRAME_BYTES: usize = 4;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BlockKind {
    Take = 1,
    Lane = 2,
}

/// The header's members that may vary. The codec (`pcm16`), the channel count (2) and the
/// rate ([`BLOCK_RATE`]) are fixed, and a block with any other value is refused.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BlockHeader {
    pub kind: BlockKind,
    pub flags: u8,
    /// 0 for a take, else a lane id from `track-ready`.
    pub lane: u8,
    pub stream: u32,
    pub block: u32,
    pub frames: u16,
    pub made_us: u64,
    pub due_us: u64,
    pub sent_us: u64,
}

impl BlockHeader {
    fn payload_bytes(&self) -> usize {
        if self.flags & FLAG_SILENT != 0 {
            0
        } else {
            usize::from(self.frames) * FRAME_BYTES
        }
    }
}

/// What `track-ready` announced, which a lane block is checked against.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BlockContext {
    lanes: u16,
    lane_block_frames: u16,
}

impl Default for BlockContext {
    /// Every lane id from 1 to 15, and [`LANE_BLOCK_FRAMES`].
    fn default() -> Self {
        Self {
            lanes: 0xfffe,
            lane_block_frames: LANE_BLOCK_FRAMES,
        }
    }
}

impl BlockContext {
    /// Ids outside 1..15 name no lane and are ignored.
    pub fn new(lanes: impl IntoIterator<Item = u8>, lane_block_frames: u16) -> Self {
        let lanes = lanes
            .into_iter()
            .filter(|id| (1..=15).contains(id))
            .fold(0, |mask, id| mask | 1 << id);
        Self {
            lanes,
            lane_block_frames,
        }
    }
}

/// A decoded block that borrows its payload: `frames` interleaved s16le stereo frames, or
/// nothing when the block is silent.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Block<'a> {
    pub header: BlockHeader,
    pub payload: &'a [u8],
}

pub fn decode_block<'a>(
    bytes: &'a [u8],
    context: &BlockContext,
) -> Result<Block<'a>, ProtocolError> {
    let (head, payload) = bytes
        .split_first_chunk::<BLOCK_HEADER_BYTES>()
        .ok_or(ProtocolError("short-header"))?;
    let u16_at = |at: usize| u16::from_le_bytes([head[at], head[at + 1]]);
    let u32_at =
        |at: usize| u32::from_le_bytes([head[at], head[at + 1], head[at + 2], head[at + 3]]);
    let u64_at = |at: usize| u64::from(u32_at(at)) | u64::from(u32_at(at + 4)) << 32;
    require(head[..2] == MAGIC, "magic")?;
    require(head[2] == VERSION, "version")?;
    let kind = match head[3] {
        1 => BlockKind::Take,
        2 => BlockKind::Lane,
        _ => return Err(ProtocolError("kind")),
    };
    let header = BlockHeader {
        kind,
        flags: head[4],
        lane: head[5],
        stream: u32_at(8),
        block: u32_at(12),
        frames: u16_at(20),
        made_us: u64_at(24),
        due_us: u64_at(32),
        sent_us: u64_at(40),
    };
    require(header.flags & !0x0f == 0, "flags")?;
    require(head[6] == PCM16, "codec")?;
    require(head[7] == CHANNELS, "channels")?;
    require(u32_at(16) == BLOCK_RATE, "rate")?;
    require(u16_at(22) == 0, "reserved")?;
    match kind {
        BlockKind::Take => {
            require(header.lane == 0, "take-lane")?;
            require(header.stream != 0, "take-stream")?;
            require(
                (1..=TAKE_MAX_FRAMES).contains(&header.frames),
                "take-frames",
            )?;
        }
        BlockKind::Lane => {
            require((1..=15).contains(&header.lane), "lane")?;
            require(context.lanes & 1 << header.lane != 0, "lane-unannounced")?;
            require(header.frames == context.lane_block_frames, "lane-frames")?;
        }
    }
    require(payload.len() == header.payload_bytes(), "payload-length")?;
    Ok(Block { header, payload })
}

/// The seat encodes blocks; a client needs this only to build its own inputs.
pub fn encode_block(
    header: &BlockHeader,
    payload: &[u8],
    context: &BlockContext,
) -> Result<Vec<u8>, ProtocolError> {
    let mut bytes = Vec::with_capacity(BLOCK_HEADER_BYTES + payload.len());
    bytes.extend_from_slice(&MAGIC);
    bytes.extend_from_slice(&[
        VERSION,
        header.kind as u8,
        header.flags,
        header.lane,
        PCM16,
        CHANNELS,
    ]);
    bytes.extend_from_slice(&header.stream.to_le_bytes());
    bytes.extend_from_slice(&header.block.to_le_bytes());
    bytes.extend_from_slice(&BLOCK_RATE.to_le_bytes());
    bytes.extend_from_slice(&header.frames.to_le_bytes());
    bytes.extend_from_slice(&[0, 0]);
    for time in [header.made_us, header.due_us, header.sent_us] {
        bytes.extend_from_slice(&time.to_le_bytes());
    }
    bytes.extend_from_slice(payload);
    decode_block(&bytes, context)?;
    Ok(bytes)
}
