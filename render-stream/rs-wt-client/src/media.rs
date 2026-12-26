//! An audio session's media streams (render-stream-audio-1.md, "Carriage per carrier"): one
//! unidirectional stream per take (`0x02`, `key_id`) or lane segment (`0x03`, lane), then blocks,
//! each behind its `u32le` length. Blocks are handed on whole and undecoded: the one byte of a
//! block read here is its flags, for a take's `last`.

const STREAM_TAKE: u8 = 0x02;
const STREAM_LANE: u8 = 0x03;
/// Reset codes, before the mapping into HTTP/3's error space.
const ERR_STALE: u32 = 0x02;
const ERR_ABANDONED: u32 = 0x03;

/// The block header alone, the least a block is.
const HEADER_BYTES: usize = 48;
/// The largest legal block: the header and 2048 frames of two 16-bit channels.
pub const MAX_BLOCK_BYTES: usize = HEADER_BYTES + 2048 * 2 * 2;
const LANE_BLOCKS: usize = 8;
const KEY_BYTES: usize = 16;
const FLAGS_AT: usize = 4;
const FLAG_LAST: u8 = 2;

/// What a stream's header says it carries.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MediaStream {
    Take([u8; KEY_BYTES]),
    Lane(u8),
}

/// What a stream's reset means.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MediaReset {
    /// The take is abandoned; its key when the header was complete.
    Abandoned(Option<[u8; KEY_BYTES]>),
    /// The lane segment ends.
    Stale,
    /// The session must close.
    Fatal,
}

/// The stream breaks the protocol, and how. The parser must not be used again.
pub type MediaViolation = &'static str;

/// Incremental parser of one media stream, for any chunk boundary.
#[derive(Default)]
pub struct MediaParser {
    /// The stream type, once read.
    kind: Option<u8>,
    /// The key or the lane, then each block's length.
    head: [u8; KEY_BYTES],
    head_len: usize,
    stream: Option<MediaStream>,
    /// The block being read and its length.
    block: Option<(usize, Vec<u8>)>,
    blocks: usize,
    last: bool,
}

impl MediaParser {
    /// What the stream carries, once its header is complete.
    pub fn stream(&self) -> Option<MediaStream> {
        self.stream
    }

    /// Fills `head` to `want` bytes; true once it holds them.
    fn fill(&mut self, want: usize, input: &mut &[u8]) -> bool {
        let n = (want - self.head_len).min(input.len());
        self.head[self.head_len..self.head_len + n].copy_from_slice(&input[..n]);
        self.head_len += n;
        *input = &input[n..];
        self.head_len == want
    }

    /// Consumes from `input` up to the end of one block. `Ok(None)` means `input` is used up.
    pub fn next(&mut self, input: &mut &[u8]) -> Result<Option<Vec<u8>>, MediaViolation> {
        let kind = match self.kind {
            Some(kind) => kind,
            None => {
                let Some((&kind, rest)) = input.split_first() else { return Ok(None) };
                if !matches!(kind, STREAM_TAKE | STREAM_LANE) {
                    return Err("unknown stream type");
                }
                *input = rest;
                *self.kind.insert(kind)
            }
        };
        if self.stream.is_none() {
            if !self.fill(if kind == STREAM_TAKE { KEY_BYTES } else { 1 }, input) {
                return Ok(None);
            }
            self.stream = Some(if kind == STREAM_TAKE {
                MediaStream::Take(self.head)
            } else if (1..=15).contains(&self.head[0]) {
                MediaStream::Lane(self.head[0])
            } else {
                return Err("lane out of range");
            });
            self.head_len = 0;
        }
        if self.block.is_none() {
            if input.is_empty() {
                return Ok(None);
            }
            if self.last || (kind == STREAM_LANE && self.blocks == LANE_BLOCKS) {
                return Err("a block past the stream's end");
            }
            if !self.fill(4, input) {
                return Ok(None);
            }
            let len = u32::from_le_bytes([self.head[0], self.head[1], self.head[2], self.head[3]]) as usize;
            if !(HEADER_BYTES..=MAX_BLOCK_BYTES).contains(&len) {
                return Err("illegal block length");
            }
            self.head_len = 0;
            self.block = Some((len, Vec::with_capacity(len)));
        }
        let Some((len, block)) = &mut self.block else { return Ok(None) };
        let n = (*len - block.len()).min(input.len());
        block.extend_from_slice(&input[..n]);
        *input = &input[n..];
        if block.len() < *len {
            return Ok(None);
        }
        let Some((_, block)) = self.block.take() else { return Ok(None) };
        self.blocks += 1;
        self.last = kind == STREAM_TAKE && block[FLAGS_AT] & FLAG_LAST != 0;
        Ok(Some(block))
    }

    /// The stream's FIN: a take ends behind its `last` block, a lane segment behind any block.
    pub fn finish(&self) -> Result<(), MediaViolation> {
        if self.stream.is_none() || self.block.is_some() || self.head_len != 0 {
            return Err("the stream ended inside its header or a block");
        }
        if self.blocks == 0 || (self.kind == Some(STREAM_TAKE) && !self.last) {
            return Err("the stream ended without its last block");
        }
        Ok(())
    }

    /// The host's reset with this application code (None: a code outside WebTransport's range).
    /// It can come at any point, the header included.
    pub fn reset(&self, code: Option<u32>) -> MediaReset {
        match (self.kind, code) {
            (None | Some(STREAM_TAKE), Some(ERR_ABANDONED)) => MediaReset::Abandoned(match self.stream {
                Some(MediaStream::Take(key)) => Some(key),
                _ => None,
            }),
            (None | Some(STREAM_LANE), Some(ERR_STALE)) => MediaReset::Stale,
            _ => MediaReset::Fatal,
        }
    }
}

/// The application code of a WebTransport stream reset, from HTTP/3's error space
/// (draft-ietf-webtrans-http3, "Resetting Data Streams").
pub(crate) fn application_code(http3: u64) -> Option<u32> {
    const FIRST: u64 = 0x52e4_a40f_a8db;
    let shifted = http3.checked_sub(FIRST)?;
    // Every 31st code is reserved.
    if (http3 - 0x21).is_multiple_of(0x1f) {
        return None;
    }
    u32::try_from(shifted - shifted / 0x1f).ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reset_codes_come_back_out_of_http3s_range() {
        for n in [0u32, 1, 2, 3, 29, 30, 31, 61, 1000, u32::MAX] {
            let http3 = 0x52e4_a40f_a8db + u64::from(n) + u64::from(n) / 0x1e;
            assert_eq!(application_code(http3), Some(n), "{n}");
        }
        assert_eq!(application_code(3), None, "an unmapped code");
        assert_eq!(application_code(0x52e4_a40f_a8db + 30), None, "a reserved one");
    }
}
