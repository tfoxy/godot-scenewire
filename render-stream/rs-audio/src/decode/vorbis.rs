//! Ogg Vorbis as Godot plays it: the first Vorbis stream's packets, cut to the pages' granule
//! positions as `libvorbis` cuts them. The pages are read here, since a sample arrives in pieces.

use std::collections::VecDeque;

use lewton::audio::{read_audio_packet_generic, PreviousWindowRight};
use lewton::header::{read_header_ident, read_header_setup, IdentHeader, SetupHeader};

use super::{Pcm, Progress};
use crate::{require, ProtocolError};

const PAGE: usize = 27;
const CONTINUED: u8 = 1;
const FIRST: u8 = 2;
const LAST: u8 = 4;
/// The most entries times dimensions over all of a stream's codebooks. `lewton` reserves a float
/// for each, and a tree leaf for each entry, before it reads them, all in one step. The books that
/// `libvorbis` writes come to under 100,000. No book within this breaks `libvorbis`'s own rule
/// for one, `ilog(dimensions) + ilog(entries) <= 24`, which takes more than 2^22 of them.
const MOST_CELLS: u64 = 1 << 20;

struct Packet {
    bytes: Vec<u8>,
    /// The position after it, on the last packet a page completes.
    granule: Option<i64>,
    last: bool,
}

#[derive(Default)]
pub(super) struct Vorbis {
    /// The bytes of the file taken: whole pages.
    at: usize,
    serial: Option<u32>,
    /// The start of a packet that goes on in the next page.
    partial: Vec<u8>,
    packets: VecDeque<Packet>,
    ended: bool,
    /// The header packets read.
    headers: u8,
    ident: Option<IdentHeader>,
    setup: Option<SetupHeader>,
    window: Option<PreviousWindowRight>,
    /// The frames the blocks have made, before any cut.
    made: i64,
    /// The position after the last frame made, once a page has said one.
    position: Option<i64>,
}

impl Vorbis {
    pub(super) fn step(
        &mut self,
        data: &[u8],
        whole: bool,
        pcm: &mut Pcm,
    ) -> Result<Progress, ProtocolError> {
        let Some(packet) = self.packets.pop_front() else {
            if !self.ended && self.page(data) {
                return Ok(Progress::Decoded);
            }
            return Ok(if self.ended || whole {
                require(self.headers == 3, "sample-vorbis")?;
                Progress::Ended
            } else {
                Progress::Starved
            });
        };
        match self.headers {
            0 => {
                let ident =
                    read_header_ident(&packet.bytes).map_err(|_| ProtocolError("sample-vorbis"))?;
                pcm.format(ident.audio_sample_rate, usize::from(ident.audio_channels))?;
                self.ident = Some(ident);
                self.headers = 1;
            }
            // The comments say nothing that is played.
            1 => self.headers = 2,
            2 => {
                let ident = self.ident.as_ref().ok_or(ProtocolError("sample-vorbis"))?;
                let sizes = (ident.blocksize_0, ident.blocksize_1);
                check_codebooks(&packet.bytes)?;
                let setup = read_header_setup(&packet.bytes, ident.audio_channels, sizes)
                    .map_err(|_| ProtocolError("sample-vorbis"))?;
                self.setup = Some(setup);
                self.window = Some(PreviousWindowRight::new());
                self.headers = 3;
            }
            _ => self.audio(&packet, pcm),
        }
        Ok(Progress::Decoded)
    }

    fn audio(&mut self, packet: &Packet, pcm: &mut Pcm) {
        let (Some(ident), Some(setup), Some(window)) = (&self.ident, &self.setup, &mut self.window)
        else {
            return;
        };
        // A damaged packet is passed over, as Godot passes it over.
        let block: Vec<Vec<f32>> =
            read_audio_packet_generic(ident, setup, &packet.bytes, window).unwrap_or_default();
        let made = block.first().map_or(0, Vec::len);
        self.made += made as i64;
        let (mut from, mut to) = (0, made);
        let cut = |over: i64| usize::try_from(over).unwrap_or(0).min(made);
        match (self.position, packet.granule) {
            // The first position says how much of the start, or of a file of one page the end,
            // is not to be heard.
            (None, Some(granule)) => {
                let over = cut(self.made.saturating_sub(granule));
                if packet.last {
                    to -= over;
                } else {
                    from = over;
                }
                self.position = Some(granule);
            }
            (None, None) => {}
            (Some(position), granule) => {
                let position = position.saturating_add(made as i64);
                if let Some(granule) = granule.filter(|_| packet.last) {
                    to -= cut(position.saturating_sub(granule));
                }
                self.position = Some(granule.unwrap_or(position));
            }
        }
        for frame in from..to {
            for channel in block.iter().take(pcm.channels) {
                pcm.push(channel.get(frame).copied().unwrap_or(0.0));
            }
        }
    }

    /// Takes the next page, if the whole of it is here. What is not a page ends the stream.
    fn page(&mut self, data: &[u8]) -> bool {
        let rest = data.get(self.at..).unwrap_or(&[]);
        if rest.len() < PAGE {
            return false;
        }
        if &rest[..4] != b"OggS" || rest[4] != 0 {
            self.ended = true;
            return true;
        }
        let kind = rest[5];
        let segments = usize::from(rest[26]);
        let Some(table) = rest.get(PAGE..PAGE + segments) else {
            return false;
        };
        let length: usize = table.iter().map(|&n| usize::from(n)).sum();
        let body = PAGE + segments;
        let Some(body) = rest.get(body..body + length) else {
            return false;
        };
        self.at += PAGE + segments + length;
        let serial = u32::from_le_bytes([rest[14], rest[15], rest[16], rest[17]]);
        if self.serial.is_none() && kind & FIRST != 0 && body.starts_with(b"\x01vorbis") {
            self.serial = Some(serial);
        }
        if self.serial != Some(serial) {
            return true;
        }
        let mut granule = [0; 8];
        granule.copy_from_slice(&rest[6..14]);
        let granule = i64::from_le_bytes(granule);
        // A page that goes on with a packet whose start is lost gives the rest of it up.
        let mut orphan = kind & CONTINUED != 0 && self.partial.is_empty();
        if kind & CONTINUED == 0 {
            self.partial.clear();
        }
        let mut at = 0;
        let first = self.packets.len();
        for &segment in table {
            let end = at + usize::from(segment);
            self.partial.extend_from_slice(&body[at..end]);
            at = end;
            if segment < 255 {
                let bytes = std::mem::take(&mut self.partial);
                if !std::mem::take(&mut orphan) {
                    self.packets.push_back(Packet {
                        bytes,
                        granule: None,
                        last: false,
                    });
                }
            }
        }
        let completed = self.packets.len() > first;
        self.ended = kind & LAST != 0;
        if let Some(packet) = self.packets.back_mut().filter(|_| completed) {
            packet.granule = (granule >= 0).then_some(granule);
            packet.last = self.ended;
        }
        true
    }
}

/// Bits of a packet, the least significant of each byte first.
struct Bits<'a> {
    bytes: &'a [u8],
    at: u64,
}

impl Bits<'_> {
    fn read(&mut self, count: u32) -> Result<u32, ProtocolError> {
        let mut value = 0;
        for bit in 0..count {
            let byte = usize::try_from(self.at / 8).ok();
            let byte = byte.and_then(|at| self.bytes.get(at));
            let byte = byte.ok_or(ProtocolError("sample-vorbis"))?;
            value |= u32::from(byte >> (self.at % 8) & 1) << bit;
            self.at += 1;
        }
        Ok(value)
    }

    fn skip(&mut self, count: u64) -> Result<(), ProtocolError> {
        self.at = self.at.saturating_add(count);
        require(self.at <= 8 * self.bytes.len() as u64, "sample-vorbis")
    }
}

/// The bits that hold `value`, as the Vorbis specification counts them.
fn ilog(value: u32) -> u32 {
    u32::BITS - value.leading_zeros()
}

/// Reads the codebooks of a setup packet as far as their sizes, before `lewton` does, and refuses
/// those it would reserve too much for. A book without dimensions is refused too: no encoder
/// writes one, and `lewton` reserves four thousand million values for its vectors.
fn check_codebooks(packet: &[u8]) -> Result<(), ProtocolError> {
    // The packet's type and "vorbis", which `lewton` checks.
    let bytes = packet.get(7..).ok_or(ProtocolError("sample-vorbis"))?;
    let mut bits = Bits { bytes, at: 0 };
    let mut cells = 0;
    for _ in 0..=bits.read(8)? {
        require(bits.read(24)? == 0x56_4342, "sample-vorbis")?;
        let dimensions = bits.read(16)?;
        let entries = bits.read(24)?;
        cells += u64::from(entries) * u64::from(dimensions);
        require(dimensions > 0 && cells <= MOST_CELLS, "sample-vorbis")?;
        if bits.read(1)? == 0 {
            // A length for each entry, or for each that the book uses.
            let sparse = bits.read(1)? == 1;
            for _ in 0..entries {
                if !sparse || bits.read(1)? == 1 {
                    bits.skip(5)?;
                }
            }
        } else {
            // The count of entries of each length, from the shortest.
            let mut length = bits.read(5)? + 1;
            let mut left = entries;
            while left > 0 {
                let number = bits.read(ilog(left))?;
                require(length <= 32 && number <= left, "sample-vorbis")?;
                left -= number;
                length += 1;
            }
        }
        let lookup = bits.read(4)?;
        require(lookup <= 2, "sample-vorbis")?;
        if lookup == 0 {
            continue;
        }
        // The minimum and the step between values.
        bits.skip(64)?;
        let width = bits.read(4)? + 1;
        bits.skip(1)?;
        let values = if lookup == 1 {
            // The largest number whose power of the dimensions is within the entries.
            let fits = |n: &u64| {
                n.checked_pow(dimensions)
                    .is_some_and(|p| p <= entries.into())
            };
            (1..).take_while(fits).count() as u64
        } else {
            u64::from(entries) * u64::from(dimensions)
        };
        bits.skip(values * u64::from(width))?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A setup packet as far as its codebooks' end: books without vectors, each of `entries`
    /// codewords of one length.
    fn setup_of(books: &[(u32, u32)]) -> Vec<u8> {
        let mut bytes = b"\x05vorbis".to_vec();
        let mut at = 0;
        let mut put = |value: u32, count: u32| {
            for bit in 0..count {
                if at % 8 == 0 {
                    bytes.push(0);
                }
                let last = bytes.last_mut().expect("a byte");
                *last |= ((value >> bit & 1) as u8) << (at % 8);
                at += 1;
            }
        };
        put(books.len() as u32 - 1, 8);
        for &(dimensions, entries) in books {
            put(0x56_4342, 24);
            put(dimensions, 16);
            put(entries, 24);
            // Ordered, all of one length, and no lookup.
            put(1, 1);
            put(ilog(entries).saturating_sub(2), 5);
            put(entries, ilog(entries));
            put(0, 4);
        }
        bytes
    }

    const REFUSED: Result<(), ProtocolError> = Err(ProtocolError("sample-vorbis"));

    #[test]
    fn books_that_together_reserve_too_much_are_refused() {
        // Each passes libvorbis's rule for one book.
        assert_eq!(check_codebooks(&setup_of(&[(1, 1 << 16); 16])), Ok(()));
        assert_eq!(check_codebooks(&setup_of(&[(1, 1 << 16); 17])), REFUSED);
    }

    #[test]
    fn one_book_past_the_cap_or_without_dimensions_is_refused() {
        assert_eq!(check_codebooks(&setup_of(&[(8, 1 << 19)])), REFUSED);
        assert_eq!(check_codebooks(&setup_of(&[(1 << 12, 1 << 12)])), REFUSED);
        assert_eq!(check_codebooks(&setup_of(&[(0, 16)])), REFUSED);
    }
}
