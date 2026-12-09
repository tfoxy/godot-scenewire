use std::hash::Hasher;

/// A fast hasher for tables keyed by a single renderer id or packed integer.
/// Use it with `BuildHasherDefault` for `u32` or `u64` keys.
#[derive(Default)]
pub struct IntegerHasher(u64);

impl Hasher for IntegerHasher {
    fn write(&mut self, _: &[u8]) {
        unreachable!("this hasher only accepts u32 and u64 keys");
    }

    #[inline]
    fn write_u32(&mut self, key: u32) {
        self.0 = u64::from(key).wrapping_mul(0x9e37_79b9_7f4a_7c15);
    }

    #[inline]
    fn write_u64(&mut self, key: u64) {
        // Mix both axes into the bucket bits even when local coordinates are integral.
        let mixed = (key ^ (key >> 33)).wrapping_mul(0xff51_afd7_ed55_8ccd);
        self.0 = mixed ^ (mixed >> 33);
    }

    #[inline]
    fn finish(&self) -> u64 {
        self.0
    }
}
