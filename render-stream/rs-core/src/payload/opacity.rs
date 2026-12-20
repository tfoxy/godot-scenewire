//! Opacity map payload decoding.

use crate::wire::{le_u32, Error};

// ------------------------------------------------------------------------------------- GOM1

pub const GOM1_MAGIC: [u8; 8] = *b"GOM1\r\n\x1a\n";

/// Typed failures of the GOM1 body grammar.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum OpacityError {
    Magic,
    Length,
    Dimensions,
    Cell,
    Flags,
    Padding,
}

impl OpacityError {
    pub fn code(self) -> &'static str {
        match self {
            Self::Magic => "opacity-magic",
            Self::Length => "opacity-length",
            Self::Dimensions => "opacity-dimensions",
            Self::Cell => "opacity-cell",
            Self::Flags => "opacity-flags",
            Self::Padding => "opacity-padding",
        }
    }
}

impl std::fmt::Display for OpacityError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(self.code())
    }
}

impl std::error::Error for OpacityError {}

impl From<OpacityError> for Error {
    fn from(e: OpacityError) -> Self {
        Error::new(e.code(), "invalid GOM1 opacity map")
    }
}

/// Borrowed, validated level-0 proof. Whole flags have empty classes and masks;
/// otherwise classes are packed, two bits per block, and masks are in mixed-block order.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct OpacityMap<'a> {
    pub width: u32,
    pub height: u32,
    pub cell_log2: u8,
    pub flags: u8,
    pub classes: &'a [u8],
    pub masks: &'a [u8],
}

pub fn decode_opacity(bytes: &[u8]) -> Result<OpacityMap<'_>, OpacityError> {
    use OpacityError::*;
    if bytes.get(..8) != Some(&GOM1_MAGIC) {
        return Err(Magic);
    }
    if bytes.len() < 18 {
        return Err(Length);
    }
    let width = le_u32(bytes, 8);
    let height = le_u32(bytes, 12);
    if width == 0 || height == 0 {
        return Err(Dimensions);
    }
    let cell_log2 = bytes[16];
    if cell_log2 > 3 {
        return Err(Cell);
    }
    let flags = bytes[17];
    if flags > 2 {
        return Err(Flags);
    }
    let mut map = OpacityMap { width, height, cell_log2, flags, classes: &[], masks: &[] };
    if flags != 0 {
        return if bytes.len() == 18 { Ok(map) } else { Err(Length) };
    }
    let bw = width.div_ceil(32) as u64;
    let n = usize::try_from(bw * height.div_ceil(32) as u64).map_err(|_| Length)?;
    let end = 18usize.checked_add(n.div_ceil(4)).ok_or(Length)?;
    let classes = bytes.get(18..end).ok_or(Length)?;
    let class = |i: usize| (classes[i / 4] >> (2 * (i % 4))) & 3;
    let mixed = (0..n).filter(|&i| class(i) == 3).count();
    let side = 32usize >> cell_log2;
    let mask_bytes = (side * side).div_ceil(8);
    let expected = end.checked_add(mixed.checked_mul(mask_bytes).ok_or(Length)?).ok_or(Length)?;
    if expected != bytes.len() {
        return Err(Length);
    }
    if n % 4 != 0 && classes.last().unwrap() >> (2 * (n % 4)) != 0 {
        return Err(Padding);
    }
    let masks = &bytes[end..];
    let mut at = 0;
    for i in 0..n {
        if class(i) != 3 {
            continue;
        }
        let x0 = (i as u64 % bw) * 32;
        let y0 = (i as u64 / bw) * 32;
        for bit in 0..side * side {
            if masks[at + bit / 8] & (1 << (bit % 8)) != 0
                && (x0 + ((bit % side) << cell_log2) as u64 >= width as u64
                    || y0 + ((bit / side) << cell_log2) as u64 >= height as u64)
            {
                return Err(Padding);
            }
        }
        at += mask_bytes;
    }
    map.classes = classes;
    map.masks = masks;
    Ok(map)
}
