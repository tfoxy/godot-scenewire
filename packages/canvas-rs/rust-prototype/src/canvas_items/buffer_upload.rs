//! Per-frame upload plan for one retained GL buffer (vertices, indices, instances, slots).
//!
//! Without orphaning, only the dirty element ranges are sub-uploaded into the existing store. With
//! [`super::ExecOptions::orphan_buffers`], a frame that uploads anything into a store it did not
//! just (re)allocate first re-specifies that store at its current capacity, so the driver can hand
//! the frame fresh storage instead of waiting for queued frames that still read the old one. An
//! orphaned store's contents are undefined, so that frame then uploads the whole used range: the
//! buffer holds exactly the same bytes as without orphaning, and pixels cannot differ.

use std::ops::Range;

/// What one buffer uploads this frame, in elements.
#[derive(Clone, Debug, PartialEq, Eq)]
pub(super) struct BufferUploads {
    /// Re-specify the store at its current capacity before the uploads.
    pub orphan: bool,
    /// Non-empty element ranges within `0..len`, uploaded in order.
    pub ranges: Vec<Range<usize>>,
}

/// The plan for a buffer whose used length is `len` elements.
/// - `all`: upload the whole used range regardless of `dirty` (a fresh list, or a grown store).
/// - `respecified`: the store was (re)allocated this frame, so it holds nothing queued frames read.
/// - `orphan_buffers`: the QA option.
pub(super) fn plan_buffer_uploads(
    len: usize,
    dirty: impl IntoIterator<Item = Range<usize>>,
    all: bool,
    respecified: bool,
    orphan_buffers: bool,
) -> BufferUploads {
    let whole = || if len == 0 { Vec::new() } else { vec![0..len] };
    let ranges: Vec<Range<usize>> = if all {
        whole()
    } else {
        dirty
            .into_iter()
            .map(|r| r.start..r.end.min(len))
            .filter(|r| r.start < r.end)
            .collect()
    };
    if orphan_buffers && !respecified && !ranges.is_empty() {
        BufferUploads { orphan: true, ranges: whole() }
    } else {
        BufferUploads { orphan: false, ranges }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Replay a plan over a store holding `old` and return what it holds afterwards: an orphan
    /// discards everything (modelled as poison bytes), then each range copies from `new`.
    fn replay(plan: &BufferUploads, old: &[u8], new: &[u8], capacity: usize) -> Vec<u8> {
        let mut store = old.to_vec();
        store.resize(capacity, 0);
        if plan.orphan {
            store.iter_mut().for_each(|b| *b = 0xEE);
        }
        for r in &plan.ranges {
            store[r.clone()].copy_from_slice(&new[r.clone()]);
        }
        store
    }

    #[test]
    fn orphaning_uploads_every_used_element_and_matches_the_sub_upload_result() {
        let capacity = 64;
        let old: Vec<u8> = (0..40).map(|i| i as u8).collect();
        let cases: [(usize, Vec<Range<usize>>); 5] = [
            (40, vec![3..5]),
            (40, vec![0..1, 10..12, 39..40]),
            (40, vec![30..90]),
            (48, vec![40..48]),
            (1, vec![0..1]),
        ];
        for (len, dirty) in cases {
            // Clean elements equal the old store; dirty ones change.
            let mut new: Vec<u8> = old.clone();
            new.resize(len, 0);
            for r in &dirty {
                for i in r.start..r.end.min(len) {
                    new[i] = 200u8.wrapping_add(i as u8);
                }
            }
            let plain = plan_buffer_uploads(len, dirty.clone(), false, false, false);
            assert!(!plain.orphan);
            let orphaned = plan_buffer_uploads(len, dirty.clone(), false, false, true);
            assert!(orphaned.orphan, "{dirty:?}");
            // Every element of the used range is uploaded after the orphan.
            let mut covered = vec![false; len];
            for r in &orphaned.ranges {
                covered[r.clone()].iter_mut().for_each(|c| *c = true);
            }
            assert!(covered.iter().all(|&c| c), "{len} {:?}", orphaned.ranges);
            let a = replay(&plain, &old, &new, capacity);
            let b = replay(&orphaned, &old, &new, capacity);
            assert_eq!(a[..len], b[..len], "{dirty:?}");
            assert_eq!(&b[..len], &new[..]);
        }
    }

    #[test]
    fn off_or_idle_or_freshly_allocated_buffers_do_not_orphan() {
        let dirty = || vec![2..4, 6..20];
        assert_eq!(
            plan_buffer_uploads(10, dirty(), false, false, false),
            BufferUploads { orphan: false, ranges: vec![2..4, 6..10] }
        );
        // Nothing dirty, or only ranges past the used length: no upload, so no orphan.
        assert_eq!(
            plan_buffer_uploads(10, Vec::new(), false, false, true),
            BufferUploads { orphan: false, ranges: vec![] }
        );
        assert_eq!(
            plan_buffer_uploads(10, vec![12..16], false, false, true),
            BufferUploads { orphan: false, ranges: vec![] }
        );
        assert_eq!(
            plan_buffer_uploads(0, vec![0..4], true, false, true),
            BufferUploads { orphan: false, ranges: vec![] }
        );
        // A store (re)allocated this frame is already fresh: the full upload needs no orphan.
        assert_eq!(
            plan_buffer_uploads(10, dirty(), true, true, true),
            BufferUploads { orphan: false, ranges: vec![0..10] }
        );
        // A full upload into the existing store still orphans it first.
        assert_eq!(
            plan_buffer_uploads(10, dirty(), true, false, true),
            BufferUploads { orphan: true, ranges: vec![0..10] }
        );
    }
}
