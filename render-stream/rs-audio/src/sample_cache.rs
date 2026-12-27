// Adapted from sts2-couch-coop sampleCache.ts; copyright 2026 Tomás Fox, Apache-2.0.
//! Decoded samples by the hash of their asset, kept across sessions.
//!
//! Past [`SAMPLE_CACHE_MAX_BYTES`] the least recently used go first. One in use never goes:
//! a voice plays it, or a registration the host announced as `store` still names it. A sample
//! that is not `store` leaves with its last voice.

use std::collections::{HashMap, HashSet};
use std::sync::Arc;

use crate::arriving::Arriving;
use crate::Sha256Hex;

/// The PCM16 bytes of the decoded samples.
pub const SAMPLE_CACHE_MAX_BYTES: usize = 32 << 20;

/// A sample as the mixer plays it: interleaved PCM16 at the output rate.
#[derive(Debug, Clone)]
pub(crate) struct Decoded {
    pub channels: u8,
    /// A `Vec` behind the count, so that sharing a converted sample does not copy it.
    pub pcm: Arc<Vec<i16>>,
}

#[derive(Debug)]
struct Entry {
    sample: Decoded,
    /// The buffer of the voices that began while the sample arrived: they play it still.
    early: Option<Arc<Arriving>>,
    store: bool,
    used: u64,
}

impl Entry {
    /// A voice holds a clone of the PCM.
    fn played(&self) -> bool {
        let early = |early: &Arc<Arriving>| Arc::strong_count(early) > 1;
        Arc::strong_count(&self.sample.pcm) > 1 || self.early.as_ref().is_some_and(early)
    }
}

#[derive(Debug, Default)]
pub(crate) struct SampleCache {
    entries: HashMap<Sha256Hex, Entry>,
    bytes: usize,
    tick: u64,
}

impl SampleCache {
    pub fn bytes(&self) -> usize {
        self.bytes
    }

    pub fn contains(&self, hash: Sha256Hex) -> bool {
        self.entries.contains_key(&hash)
    }

    pub fn get(&mut self, hash: Sha256Hex) -> Option<Decoded> {
        self.tick += 1;
        let entry = self.entries.get_mut(&hash)?;
        entry.used = self.tick;
        Some(entry.sample.clone())
    }

    pub fn insert(&mut self, hash: Sha256Hex, sample: Decoded, store: bool) {
        self.tick += 1;
        self.bytes += sample.pcm.len() * 2;
        let entry = Entry {
            sample,
            early: None,
            store,
            used: self.tick,
        };
        if let Some(old) = self.entries.insert(hash, entry) {
            self.bytes -= old.sample.pcm.len() * 2;
        }
    }

    /// Voices play the sample of `hash` from `early`: it is in use as long as they do.
    pub fn hold_early(&mut self, hash: Sha256Hex, early: Arc<Arriving>) {
        if let Some(entry) = self.entries.get_mut(&hash) {
            entry.early = Some(early);
        }
    }

    /// The host announced the sample's store class.
    pub fn set_store(&mut self, hash: Sha256Hex, store: bool) {
        if let Some(entry) = self.entries.get_mut(&hash) {
            entry.store = store;
        }
    }

    /// Lets go of what may go. `registered` are the hashes `store` registrations name.
    pub fn trim(&mut self, registered: impl FnOnce() -> HashSet<Sha256Hex>) {
        let bytes = &mut self.bytes;
        self.entries.retain(|_, entry| {
            if entry
                .early
                .as_ref()
                .is_some_and(|early| Arc::strong_count(early) == 1)
            {
                entry.early = None;
            }
            let keep = entry.store || entry.played();
            if !keep {
                *bytes -= entry.sample.pcm.len() * 2;
            }
            keep
        });
        if self.bytes <= SAMPLE_CACHE_MAX_BYTES {
            return;
        }
        let registered = registered();
        let mut idle: Vec<(u64, Sha256Hex)> = self
            .entries
            .iter()
            .filter(|(hash, entry)| !entry.played() && !registered.contains(hash))
            .map(|(hash, entry)| (entry.used, *hash))
            .collect();
        idle.sort_unstable_by_key(|(used, _)| *used);
        for (_, hash) in idle {
            if self.bytes <= SAMPLE_CACHE_MAX_BYTES {
                break;
            }
            if let Some(entry) = self.entries.remove(&hash) {
                self.bytes -= entry.sample.pcm.len() * 2;
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::Hex;

    fn hash(n: u8) -> Sha256Hex {
        Hex([n; 32])
    }

    /// A stored sample of `megabytes`.
    fn insert(cache: &mut SampleCache, n: u8, megabytes: usize, store: bool) {
        let sample = Decoded {
            channels: 1,
            pcm: vec![0; megabytes << 19].into(),
        };
        cache.insert(hash(n), sample, store);
    }

    fn held(cache: &SampleCache) -> Vec<u8> {
        (0..10).filter(|n| cache.contains(hash(*n))).collect()
    }

    #[test]
    fn the_least_recently_used_goes_first() {
        let mut cache = SampleCache::default();
        for n in 0..4 {
            insert(&mut cache, n, 8, true);
        }
        cache.trim(HashSet::new);
        assert_eq!(cache.bytes(), SAMPLE_CACHE_MAX_BYTES);
        assert_eq!(held(&cache), [0, 1, 2, 3]);
        assert!(cache.get(hash(0)).is_some());
        insert(&mut cache, 4, 16, true);
        cache.trim(HashSet::new);
        assert_eq!(held(&cache), [0, 3, 4]);
        assert_eq!(cache.bytes(), SAMPLE_CACHE_MAX_BYTES);
    }

    #[test]
    fn a_sample_in_use_never_goes() {
        let mut cache = SampleCache::default();
        insert(&mut cache, 0, 20, true);
        insert(&mut cache, 1, 20, true);
        insert(&mut cache, 2, 20, true);
        // A voice holds 0, and a registration names 1.
        let voice = cache.get(hash(0));
        cache.trim(|| HashSet::from([hash(1)]));
        assert_eq!(held(&cache), [0, 1]);
        assert!(cache.bytes() > SAMPLE_CACHE_MAX_BYTES);
        drop(voice);
        cache.trim(|| HashSet::from([hash(1)]));
        assert_eq!(held(&cache), [1]);
    }

    #[test]
    fn a_sample_not_to_be_stored_goes_with_its_last_voice() {
        let mut cache = SampleCache::default();
        insert(&mut cache, 0, 1, false);
        let voice = cache.get(hash(0));
        cache.trim(HashSet::new);
        assert_eq!(held(&cache), [0]);
        drop(voice);
        cache.trim(HashSet::new);
        assert_eq!((held(&cache), cache.bytes()), (vec![], 0));
        // Announced as stored, it stays.
        insert(&mut cache, 1, 1, false);
        cache.set_store(hash(1), true);
        cache.trim(HashSet::new);
        assert_eq!(held(&cache), [1]);
    }
}
