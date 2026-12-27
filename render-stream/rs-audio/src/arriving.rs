//! The PCM of a sample that voices play while it arrives: one writer on the control side,
//! readers on the render side, and no lock between them.
//!
//! The table of chunks is made for all the frames the sample may hold, and each chunk when the
//! first sample in it is written. A frame is published after it is written and does not change,
//! so reading one is a load: nothing on the reading side allocates, frees or waits.

use std::sync::atomic::{AtomicI16, AtomicU64, Ordering};
use std::sync::OnceLock;

/// Samples in one chunk, as a power of two.
const CHUNK_BITS: u32 = 13;
const CHUNK: usize = 1 << CHUNK_BITS;

/// The most samples one buffer may be made for. A longer sample is played once it is whole.
pub(crate) const ARRIVING_SAMPLES_MAX: usize = 1 << 28;

#[derive(Debug)]
pub(crate) struct Arriving {
    chunks: Box<[OnceLock<Box<[AtomicI16]>>]>,
    /// The frames published, and in the lowest bit whether they are all there are.
    state: AtomicU64,
    /// 1 or 2.
    channels: usize,
}

impl Arriving {
    /// Room for `frames` frames of `channels`. None past [`ARRIVING_SAMPLES_MAX`].
    pub fn new(channels: usize, frames: usize) -> Option<Self> {
        let samples = frames.checked_mul(channels)?;
        if channels == 0 || samples > ARRIVING_SAMPLES_MAX {
            return None;
        }
        Some(Self {
            chunks: (0..samples.div_ceil(CHUNK))
                .map(|_| OnceLock::new())
                .collect(),
            state: AtomicU64::new(0),
            channels,
        })
    }

    pub fn channels(&self) -> usize {
        self.channels
    }

    /// The frames that may be read, and whether no more follow.
    pub fn state(&self) -> (usize, bool) {
        let state = self.state.load(Ordering::Acquire);
        ((state >> 1) as usize, state & 1 != 0)
    }

    /// The interleaved sample `at`. Zero for one that is not written.
    pub fn get(&self, at: usize) -> i16 {
        self.chunks
            .get(at >> CHUNK_BITS)
            .and_then(OnceLock::get)
            .map_or(0, |chunk| chunk[at & (CHUNK - 1)].load(Ordering::Relaxed))
    }

    /// Publishes what `pcm`, the sample from its start and interleaved, holds past what is
    /// published. `whole` says that it is all of it. The one writer calls this.
    pub fn publish(&self, pcm: &[i16], whole: bool) {
        let from = self.state().0 * self.channels;
        let room = self.chunks.len() * CHUNK;
        let frames = pcm.len().min(room) / self.channels;
        for (at, sample) in pcm
            .iter()
            .enumerate()
            .take(frames * self.channels)
            .skip(from)
        {
            let chunk = self.chunks[at >> CHUNK_BITS]
                .get_or_init(|| (0..CHUNK).map(|_| AtomicI16::new(0)).collect());
            chunk[at & (CHUNK - 1)].store(*sample, Ordering::Relaxed);
        }
        let state = (frames as u64) << 1 | u64::from(whole);
        self.state.store(state, Ordering::Release);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn frames_are_read_as_published() {
        let arriving = Arriving::new(2, 10_000).expect("fits");
        assert_eq!(arriving.state(), (0, false));
        let pcm: Vec<i16> = (0..20_000).map(|n| n as i16).collect();
        arriving.publish(&pcm[..9000], false);
        assert_eq!(arriving.state(), (4500, false));
        assert_eq!(arriving.get(8999), 8999);
        arriving.publish(&pcm, true);
        assert_eq!(arriving.state(), (10_000, true));
        assert!((0..20_000).all(|at| arriving.get(at) == pcm[at]));
    }

    /// What a reader on another thread may count, it may read, also across new chunks.
    #[test]
    fn a_reader_on_another_thread_sees_what_is_counted() {
        const FRAMES: usize = 5 * CHUNK;
        let sample = |at: usize| (at % 30_000) as i16 + 1;
        let pcm: Vec<i16> = (0..2 * FRAMES).map(sample).collect();
        for round in 0..50 {
            let arriving = Arriving::new(2, FRAMES).expect("fits");
            std::thread::scope(|scope| {
                let reader = scope.spawn(|| {
                    let mut seen = 0;
                    loop {
                        let (frames, whole) = arriving.state();
                        assert!(frames >= seen, "{frames} after {seen}");
                        // The newest first: it is the likeliest not to be there.
                        for at in (2 * seen..2 * frames).rev() {
                            assert_eq!(arriving.get(at), sample(at), "sample {at}");
                        }
                        seen = frames;
                        if whole {
                            return seen;
                        }
                        std::hint::spin_loop();
                    }
                });
                let mut to = 0;
                while to < FRAMES {
                    to = (to + 1 + round * 37 + to % 701).min(FRAMES);
                    arriving.publish(&pcm[..2 * to], to == FRAMES);
                }
                assert_eq!(reader.join().expect("reader"), FRAMES);
            });
        }
    }

    #[test]
    fn there_is_no_room_past_the_most_it_is_made_for() {
        assert!(Arriving::new(2, ARRIVING_SAMPLES_MAX).is_none());
        assert!(Arriving::new(1, usize::MAX).is_none());
        assert!(Arriving::new(0, 1).is_none());
    }
}
