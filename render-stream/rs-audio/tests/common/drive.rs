//! Builds blocks and cues and drives a mixer, for the mixer tests.
//! Each test binary uses its own part.
#![allow(dead_code)]

use render_stream_audio::{
    decode_block, encode_block, key_id, BlockContext, BlockHeader, BlockKind, Control, Cue,
    CueKind, Lane, Render, Sha256Hex, FLAG_FIRST, FLAG_GAP, FLAG_LAST, FLAG_SILENT,
};

pub const QUANTUM: usize = 128;

pub fn cue(key: &str, group: &str, volume: f64, pitch: f64) -> Cue {
    Cue {
        key_id: key_id(key).expect("key"),
        key: key.into(),
        kind: CueKind::Oneshot,
        group: group.into(),
        pitch,
        volume,
    }
}

pub fn lane(id: u8, group: &str) -> Lane {
    Lane {
        id,
        name: group.into(),
        group: group.into(),
    }
}

fn block_bytes(header: BlockHeader, sample: impl Fn(usize) -> [i16; 2]) -> Vec<u8> {
    let mut payload = Vec::new();
    if header.flags & FLAG_SILENT == 0 {
        for frame in 0..usize::from(header.frames) {
            for channel in sample(frame) {
                payload.extend_from_slice(&channel.to_le_bytes());
            }
        }
    }
    encode_block(&header, &payload, &BlockContext::default()).expect("block")
}

pub struct TakeBlock {
    pub stream: u32,
    pub index: u32,
    pub frames: u16,
    pub last: bool,
    pub silent: bool,
}

pub fn take_block(control: &mut Control, block: &TakeBlock, sample: impl Fn(usize) -> [i16; 2]) {
    let mut flags = 0;
    if block.index == 0 {
        flags |= FLAG_FIRST;
    }
    if block.last {
        flags |= FLAG_LAST;
    }
    if block.silent {
        flags |= FLAG_SILENT;
    }
    let header = BlockHeader {
        kind: BlockKind::Take,
        flags,
        lane: 0,
        stream: block.stream,
        block: block.index,
        frames: block.frames,
        made_us: 0,
        due_us: 0,
        sent_us: 0,
    };
    let bytes = block_bytes(header, sample);
    let block = decode_block(&bytes, &BlockContext::default()).expect("block");
    control.take_block(&block).expect("take block");
}

pub struct LaneBlock {
    pub lane: u8,
    pub stream: u32,
    pub index: u32,
    pub gap: bool,
    pub due_us: u64,
}

pub fn lane_block(
    control: &mut Control,
    block: &LaneBlock,
    lane: &Lane,
    now_ms: f64,
    sample: impl Fn(usize) -> [i16; 2],
) {
    let header = BlockHeader {
        kind: BlockKind::Lane,
        flags: if block.gap { FLAG_GAP } else { 0 },
        lane: block.lane,
        stream: block.stream,
        block: block.index,
        frames: 512,
        made_us: 0,
        due_us: block.due_us,
        sent_us: 0,
    };
    let bytes = block_bytes(header, sample);
    let block = decode_block(&bytes, &BlockContext::default()).expect("block");
    control
        .lane_block(&block, lane, now_ms)
        .expect("lane block");
}

pub const TAKE_HASH: Sha256Hex = render_stream_audio::Hex([7; 32]);

/// A whole take of `frames` frames of `value`, streamed with no cue waiting and held if the
/// store has room. Returns whether it was.
pub fn hold_take(control: &mut Control, stream: u32, key: &str, frames: u32, value: i16) -> bool {
    let id = key_id(key).expect("key");
    control
        .take_start(stream, id, frames, &[])
        .expect("take start");
    stream_take(control, stream, frames, value);
    control
        .take_ready(stream, id, TAKE_HASH)
        .expect("take ready")
        .kept
}

/// The blocks of a take of `frames` frames of `value`.
pub fn stream_take(control: &mut Control, stream: u32, frames: u32, value: i16) {
    stream_take_with(control, stream, frames, value, |_| {});
}

/// [`stream_take`], calling `after` behind each block.
pub fn stream_take_with(
    control: &mut Control,
    stream: u32,
    frames: u32,
    value: i16,
    mut after: impl FnMut(&mut Control),
) {
    let mut left = frames;
    let mut index = 0;
    while left > 0 {
        let now = left.min(2048);
        left -= now;
        let block = TakeBlock {
            stream,
            index,
            frames: now as u16,
            last: left == 0,
            silent: false,
        };
        take_block(control, &block, |_| [value, value]);
        after(control);
        index += 1;
    }
}

pub fn render(render: &mut Render, frames: usize) -> Vec<f32> {
    let mut out = vec![0.0; frames * 2];
    render.render(&mut out);
    out
}
