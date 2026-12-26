//! A bounded single-producer single-consumer queue. Neither end allocates, locks or waits, so
//! the real-time thread can hold either one.

use std::cell::UnsafeCell;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Arc;

struct Ring<T> {
    slots: Box<[UnsafeCell<Option<T>>]>,
    /// Items taken so far. Written by the consumer only.
    head: AtomicUsize,
    /// Items put so far. Written by the producer only.
    tail: AtomicUsize,
}

// SAFETY: there is one `Producer` and one `Consumer`, neither can be cloned, and both take
// `&mut self`. A slot between `head` and `tail` belongs to the consumer and every other slot to
// the producer; the release stores of the two indices hand a slot over.
unsafe impl<T: Send> Sync for Ring<T> {}

pub(crate) struct Producer<T>(Arc<Ring<T>>);

pub(crate) struct Consumer<T>(Arc<Ring<T>>);

/// `capacity` must be a power of two, so that the indices may wrap.
pub(crate) fn queue<T: Send>(capacity: usize) -> (Producer<T>, Consumer<T>) {
    assert!(capacity.is_power_of_two());
    let ring = Arc::new(Ring {
        slots: (0..capacity).map(|_| UnsafeCell::new(None)).collect(),
        head: AtomicUsize::new(0),
        tail: AtomicUsize::new(0),
    });
    (Producer(ring.clone()), Consumer(ring))
}

impl<T> Producer<T> {
    pub fn is_full(&self) -> bool {
        let tail = self.0.tail.load(Ordering::Relaxed);
        tail.wrapping_sub(self.0.head.load(Ordering::Acquire)) == self.0.slots.len()
    }

    /// Gives `value` back when the queue is full.
    pub fn push(&mut self, value: T) -> Result<(), T> {
        if self.is_full() {
            return Err(value);
        }
        let tail = self.0.tail.load(Ordering::Relaxed);
        let slot = &self.0.slots[tail & (self.0.slots.len() - 1)];
        // SAFETY: the queue is not full, so the consumer is not reading this slot.
        unsafe { *slot.get() = Some(value) };
        self.0.tail.store(tail.wrapping_add(1), Ordering::Release);
        Ok(())
    }
}

impl<T> Consumer<T> {
    pub fn pop(&mut self) -> Option<T> {
        let head = self.0.head.load(Ordering::Relaxed);
        if head == self.0.tail.load(Ordering::Acquire) {
            return None;
        }
        let slot = &self.0.slots[head & (self.0.slots.len() - 1)];
        // SAFETY: the queue is not empty, so the producer is not writing this slot.
        let value = unsafe { (*slot.get()).take() };
        self.0.head.store(head.wrapping_add(1), Ordering::Release);
        value
    }
}

#[cfg(test)]
mod tests {
    use super::queue;

    #[test]
    fn refuses_when_full_and_keeps_order() {
        let (mut put, mut take) = queue(4);
        for n in 0..4 {
            assert_eq!(put.push(n), Ok(()));
        }
        assert_eq!(put.push(4), Err(4));
        assert_eq!(take.pop(), Some(0));
        assert_eq!(put.push(4), Ok(()));
        for n in 1..5 {
            assert_eq!(take.pop(), Some(n));
        }
        assert_eq!(take.pop(), None);
    }

    #[test]
    fn carries_every_item_across_threads() {
        const COUNT: u32 = 100_000;
        let (mut put, mut take) = queue::<Box<u32>>(8);
        let producer = std::thread::spawn(move || {
            for n in 0..COUNT {
                let mut item = Box::new(n);
                while let Err(back) = put.push(item) {
                    item = back;
                    std::thread::yield_now();
                }
            }
        });
        let mut expected = 0;
        while expected < COUNT {
            match take.pop() {
                Some(item) => {
                    assert_eq!(*item, expected);
                    expected += 1;
                }
                None => std::thread::yield_now(),
            }
        }
        producer.join().expect("producer");
    }
}
