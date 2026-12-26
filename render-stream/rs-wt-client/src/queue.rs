//! What the network thread and the owner share: the session state, the messages and responses
//! waiting for the owner. Every lock is held for a queue operation only.

use std::collections::{HashSet, VecDeque};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Mutex, MutexGuard, PoisonError};

use tokio::sync::Notify;

use crate::frame::Message;
use crate::{ConnectOutcome, Response, ResponseBody, State};

/// The least a waiting message counts against the byte limit, so a run of empty messages is
/// bounded too.
const MIN_COST: usize = 64;

/// What a message of `len` bytes counts against the limit.
fn cost(len: usize) -> usize {
    len.max(MIN_COST)
}

struct Inner {
    state: State,
    outcome: ConnectOutcome,
    close: Option<(u16, String)>,
    messages: VecDeque<Message>,
    queued: usize,
    /// The owner asked to close: what still arrives is read and thrown away.
    discard: bool,
    /// Requests with no response yet; cancelling one removes it here, so it is never answered.
    pending: HashSet<u64>,
    responses: VecDeque<Response>,
}

impl Inner {
    /// Records how the connect ended; the first record stays.
    fn settle(&mut self, outcome: ConnectOutcome) {
        if self.outcome == ConnectOutcome::Pending {
            self.outcome = outcome;
        }
    }
}

pub(crate) struct Shared {
    inner: Mutex<Inner>,
    /// Signalled when the queue gets shorter or starts discarding; the live reader waits on it.
    room: Notify,
    /// Counts the reader's starts and ends of waiting for room: odd while it waits.
    pauses: AtomicU64,
    limit: usize,
}

impl Shared {
    pub fn new(limit: usize) -> Self {
        Self {
            inner: Mutex::new(Inner {
                state: State::Connecting,
                outcome: ConnectOutcome::Pending,
                close: None,
                messages: VecDeque::new(),
                queued: 0,
                discard: false,
                pending: HashSet::new(),
                responses: VecDeque::new(),
            }),
            room: Notify::new(),
            pauses: AtomicU64::new(0),
            limit,
        }
    }

    fn lock(&self) -> MutexGuard<'_, Inner> {
        self.inner.lock().unwrap_or_else(PoisonError::into_inner)
    }

    pub fn state(&self) -> State {
        self.lock().state
    }

    pub fn close_info(&self) -> Option<(u16, String)> {
        self.lock().close.clone()
    }

    pub fn connect_outcome(&self) -> ConnectOutcome {
        self.lock().outcome
    }

    /// The session opened. A close the owner asked for meanwhile keeps its state and
    /// outcome.
    pub fn set_open(&self) {
        let mut inner = self.lock();
        inner.settle(ConnectOutcome::Open);
        if inner.state == State::Connecting {
            inner.state = State::Open;
        }
    }

    /// The owner's close: false when there is nothing left to close. A connect still pending has
    /// failed, whatever it goes on to do.
    pub fn begin_close(&self) -> bool {
        let mut inner = self.lock();
        if !matches!(inner.state, State::Connecting | State::Open) {
            return false;
        }
        inner.settle(ConnectOutcome::Failed);
        inner.state = State::Closing;
        inner.discard = true;
        drop(inner);
        self.room.notify_one();
        true
    }

    /// Lets a paused reader run on: the client is going away.
    pub fn discard(&self) {
        self.lock().discard = true;
        self.room.notify_one();
    }

    /// Ends a connect whose timeout passed.
    pub fn unanswered(&self, reason: String) {
        self.lock().settle(ConnectOutcome::NoAnswer);
        self.closed(1006, reason);
    }

    /// Ends the session: every unanswered request fails and the state becomes Closed. The first
    /// call wins. Call it only once everything received has been queued.
    pub fn closed(&self, code: u16, reason: String) {
        let mut inner = self.lock();
        if inner.state == State::Closed {
            return;
        }
        inner.settle(ConnectOutcome::Failed);
        let mut unanswered: Vec<u64> = inner.pending.drain().collect();
        unanswered.sort_unstable();
        for id in unanswered {
            inner.responses.push_back(Response { id, result: Err(SESSION_CLOSED.into()) });
        }
        inner.state = State::Closed;
        inner.close = Some((code, reason));
    }

    /// Whether a message of `len` bytes may be read now: it fits under the limit, or it would be
    /// the only one waiting, or it is to be thrown away. The reader is the only producer, so
    /// room once seen stays until it pushes.
    pub fn has_room(&self, len: usize) -> bool {
        let inner = self.lock();
        inner.discard || inner.messages.is_empty() || inner.queued.saturating_add(cost(len)) <= self.limit
    }

    /// Returns once there is room for a message of `len` bytes; only the reader calls it.
    pub async fn wait_for_room(&self, len: usize) {
        if self.has_room(len) {
            return;
        }
        self.pauses.fetch_add(1, Ordering::Relaxed);
        while !self.has_room(len) {
            self.room.notified().await;
        }
        self.pauses.fetch_add(1, Ordering::Relaxed);
    }

    /// Odd while the reader waits for room, and changed by every such wait.
    pub fn reader_pauses(&self) -> u64 {
        self.pauses.load(Ordering::Relaxed)
    }

    /// Queues a message there was room for.
    pub fn push(&self, message: Message) {
        let mut inner = self.lock();
        if inner.discard {
            return;
        }
        inner.queued = inner.queued.saturating_add(cost(message.data.len()));
        inner.messages.push_back(message);
    }

    pub fn take_message(&self) -> Option<Message> {
        let mut inner = self.lock();
        let m = inner.messages.pop_front()?;
        inner.queued -= cost(m.data.len());
        drop(inner);
        self.room.notify_one();
        Some(m)
    }

    pub fn available(&self) -> usize {
        self.lock().messages.len()
    }

    /// Bytes counted against the limit.
    pub fn queued_bytes(&self) -> usize {
        self.lock().queued
    }

    /// Registers a request. False when the session has ended, and then it is already answered.
    pub fn request(&self, id: u64) -> bool {
        let mut inner = self.lock();
        if inner.state == State::Closed {
            inner.responses.push_back(Response { id, result: Err(SESSION_CLOSED.into()) });
            return false;
        }
        inner.pending.insert(id);
        true
    }

    pub fn answer(&self, id: u64, result: Result<ResponseBody, String>) {
        let mut inner = self.lock();
        if inner.pending.remove(&id) {
            inner.responses.push_back(Response { id, result });
        }
    }

    pub fn cancel(&self, id: u64) {
        let mut inner = self.lock();
        inner.pending.remove(&id);
        inner.responses.retain(|r| r.id != id);
    }

    pub fn take_response(&self) -> Option<Response> {
        self.lock().responses.pop_front()
    }
}

pub(crate) const SESSION_CLOSED: &str = "session closed";

#[cfg(test)]
mod tests {
    use super::*;

    fn msg(n: usize) -> Message {
        Message { text: false, data: vec![0; n] }
    }

    /// What the reader does with a message: read it only with room for it.
    fn offer(q: &Shared, m: Message) -> bool {
        let room = q.has_room(m.data.len());
        if room {
            q.push(m);
        }
        room
    }

    #[test]
    fn a_close_while_connecting_settles_the_outcome() {
        let q = Shared::new(1000);
        assert!(q.begin_close());
        assert_eq!(q.connect_outcome(), ConnectOutcome::Failed, "at once");
        q.set_open();
        assert_eq!(q.connect_outcome(), ConnectOutcome::Failed, "the connect finished after it");

        let q = Shared::new(1000);
        assert!(q.begin_close());
        q.unanswered("late".into());
        assert_eq!(q.connect_outcome(), ConnectOutcome::Failed, "the timeout passed after it");

        let q = Shared::new(1000);
        q.set_open();
        assert!(q.begin_close());
        assert_eq!(q.connect_outcome(), ConnectOutcome::Open);
    }

    #[test]
    fn the_limit_admits_one_message_and_then_holds() {
        let q = Shared::new(1000);
        assert!(offer(&q, msg(5000)), "one message of any size");
        assert!(!offer(&q, msg(1)), "full");
        assert_eq!(q.take_message().unwrap().data.len(), 5000);
        assert!(offer(&q, msg(600)));
        assert!(offer(&q, msg(400)), "exactly the limit");
        assert!(!offer(&q, msg(1)));
        assert_eq!(q.queued_bytes(), 1000);
        assert_eq!(q.available(), 2);
        q.take_message();
        assert!(offer(&q, msg(600)));
    }

    #[test]
    fn empty_messages_count() {
        let q = Shared::new(10 * MIN_COST);
        for _ in 0..10 {
            assert!(offer(&q, msg(0)));
        }
        assert!(!offer(&q, msg(0)));
        assert_eq!(q.available(), 10);
    }

    #[test]
    fn a_closing_queue_keeps_what_it_has_and_takes_no_more() {
        let q = Shared::new(100);
        assert!(offer(&q, msg(100)));
        assert!(q.begin_close());
        assert!(!q.begin_close());
        assert!(offer(&q, msg(100)), "taken and thrown away");
        assert_eq!(q.available(), 1);
        assert_eq!(q.state(), State::Closing);
    }

    #[test]
    fn closed_answers_every_request_once_and_cancel_answers_none() {
        let q = Shared::new(100);
        assert!(q.request(1));
        assert!(q.request(2));
        assert!(q.request(3));
        q.cancel(2);
        q.answer(2, Err("late".into()));
        q.answer(3, Err("own".into()));
        q.closed(1000, "a".into());
        q.closed(1006, "b".into());
        assert_eq!(q.close_info(), Some((1000, "a".into())));
        let got: Vec<_> = std::iter::from_fn(|| q.take_response()).map(|r| (r.id, r.result.unwrap_err())).collect();
        assert_eq!(got, vec![(3, "own".to_string()), (1, SESSION_CLOSED.to_string())]);
        assert!(!q.request(4));
        assert_eq!(q.take_response().unwrap().id, 4);
    }
}
