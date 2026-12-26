//! The WebTransport stream headers that precede length-prefixed blocks.

use crate::{require, Hex, KeyId, ProtocolError};

const TAKE: u8 = 0x02;
const LANE: u8 = 0x03;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum MediaPrefix {
    /// One take stream.
    Take { key_id: KeyId },
    /// One lane segment stream.
    Lane { lane: u8 },
}

/// `bytes` is exactly the header, without any block after it.
pub fn decode_prefix(bytes: &[u8]) -> Result<MediaPrefix, ProtocolError> {
    match bytes {
        [TAKE, id @ ..] => Ok(MediaPrefix::Take {
            key_id: Hex(id.try_into().map_err(|_| ProtocolError("prefix-length"))?),
        }),
        [LANE, lane] => {
            require((1..=15).contains(lane), "lane")?;
            Ok(MediaPrefix::Lane { lane: *lane })
        }
        _ => Err(ProtocolError("prefix")),
    }
}

/// The client never sends a stream; this serves its own inputs.
pub fn encode_prefix(prefix: &MediaPrefix) -> Result<Vec<u8>, ProtocolError> {
    let bytes = match prefix {
        MediaPrefix::Take { key_id } => [&[TAKE], key_id.0.as_slice()].concat(),
        MediaPrefix::Lane { lane } => vec![LANE, *lane],
    };
    decode_prefix(&bytes)?;
    Ok(bytes)
}
