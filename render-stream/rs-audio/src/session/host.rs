//! What the host sends: texts, take and lane blocks, and the answers to the asset requests.

use sha2::Digest;

use super::{
    Connection, Fetch, Link, Outgoing, Ready, Response, Session, TakeStream, ACK_STEP_BYTES,
    EARLY_MEDIA_MAX_BYTES, NO_REPLY_GRACE_MS,
};
use crate::{
    decode_block, decode_error, decode_handshake, decode_host_text, require, Block, BlockContext,
    BlockKind, CueKind, FetchFailure, GodotState, Handshake, HostEvent, HostText, KeyId, LaneState,
    ProtocolError, Sha256Hex, TrackReady, FLAG_LAST, HAVE_MAX_IDS, LANE_BLOCK_FRAMES, TAKES_MAX,
};

/// How the host's `track-error` of an open connection begins.
const ERROR_PREFIX: &str = r#"{"type":"track-error""#;

type Checked = Result<(), ProtocolError>;

impl Session {
    /// A control text; an empty one is the host's keepalive.
    pub fn text(&mut self, link: &mut impl Link, now_ms: f64, text: &str) -> Option<f64> {
        self.received(link, now_ms, |session| session.on_text(text, now_ms))
    }

    /// A WebSocket's binary message: one whole block, a take's or a lane's by its header. A
    /// take's block belongs to the key of the `take-start` that named its stream. The carrier
    /// keeps the host's order, so a block that is ahead of the snapshot or of its `take-start`
    /// breaks the protocol; one of an abandoned take is ignored.
    pub fn binary(&mut self, link: &mut impl Link, now_ms: f64, message: &[u8]) -> Option<f64> {
        self.received(link, now_ms, |session| session.on_binary(message, now_ms))
    }

    /// A take's next block, whole and undecoded, from the stream that `key_id` heads.
    pub fn take_block(
        &mut self,
        link: &mut impl Link,
        now_ms: f64,
        key_id: [u8; 16],
        block: &[u8],
    ) -> Option<f64> {
        self.received(link, now_ms, |session| {
            session.on_take_block(crate::Hex(key_id), block)
        })
    }

    /// The take's stream ended behind its `last` block, which has said as much already.
    pub fn take_end(
        &mut self,
        link: &mut impl Link,
        now_ms: f64,
        _key_id: [u8; 16],
    ) -> Option<f64> {
        self.received(link, now_ms, |_| Ok(()))
    }

    /// The host reset the take's stream. Nothing is dropped for that alone: the reset may
    /// overtake the texts or trail those of the next take of its key, and the
    /// `take-unavailable` the host sends with it says what ends.
    pub fn take_abandoned(
        &mut self,
        link: &mut impl Link,
        now_ms: f64,
        _key_id: [u8; 16],
    ) -> Option<f64> {
        self.received(link, now_ms, |_| Ok(()))
    }

    /// A lane's next block, whole and undecoded.
    pub fn lane_block(
        &mut self,
        link: &mut impl Link,
        now_ms: f64,
        lane: u8,
        block: &[u8],
    ) -> Option<f64> {
        self.received(link, now_ms, |session| {
            session.on_lane_block(lane, block, now_ms)
        })
    }

    /// The answer to a request made through [`Link::get`], whole; `Err` says why no reply
    /// arrived. An owner that reads a body as it comes calls [`Session::resource_head`],
    /// [`Session::resource_piece`] and [`Session::resource_end`] instead.
    ///
    /// No answer ends the session. A sample that 503 or no reply kept away is asked for again
    /// at its next voice, no sooner than [`crate::SAMPLE_RETRY_MS`]; any other status than
    /// 200, a coded body, a body that is not the one its hash names and a file that cannot be
    /// decoded leave it silent until the connection ends. [`Session::counters`] counts each.
    pub fn resource(
        &mut self,
        link: &mut impl Link,
        now_ms: f64,
        id: u64,
        result: Result<Response, &str>,
    ) -> Option<f64> {
        match result {
            Ok(response) => {
                self.on_head(now_ms, id, response.status, response.coding);
                self.on_piece(id, response.body);
                self.on_end(now_ms, id, Ok(()));
            }
            Err(reason) => self.on_end(now_ms, id, Err(reason)),
        }
        self.settle(link, now_ms)
    }

    /// The head of the answer to a request. With status 200 and no coding the body follows
    /// through [`Session::resource_piece`] and [`Session::resource_end`] closes it; any other
    /// head is the last that is heard of the request.
    pub fn resource_head(
        &mut self,
        link: &mut impl Link,
        now_ms: f64,
        id: u64,
        status: u16,
        coding: u8,
    ) -> Option<f64> {
        self.on_head(now_ms, id, status, coding);
        self.settle(link, now_ms)
    }

    /// The next bytes of a body, of any length. A voice may start on them before the last
    /// arrive.
    pub fn resource_piece(
        &mut self,
        link: &mut impl Link,
        now_ms: f64,
        id: u64,
        bytes: &[u8],
    ) -> Option<f64> {
        self.on_piece(id, bytes);
        self.settle(link, now_ms)
    }

    /// The body is all here, or `Err` says why the rest does not come: also a body that is
    /// shorter than announced, and one that stopped for longer than the owner waits, neither
    /// of which the session can see.
    pub fn resource_end(
        &mut self,
        link: &mut impl Link,
        now_ms: f64,
        id: u64,
        result: Result<(), &str>,
    ) -> Option<f64> {
        self.on_end(now_ms, id, result);
        self.settle(link, now_ms)
    }

    fn on_head(&mut self, now_ms: f64, id: u64, status: u16, coding: u8) {
        let Some(connection) = self.live() else {
            return;
        };
        let Some(fetch) = connection.fetches.get_mut(&id) else {
            return;
        };
        let failure = match (status, coding) {
            (200, 0) => {
                fetch.digest.get_or_insert_with(Default::default);
                return;
            }
            (503, _) => FetchFailure::Passing,
            _ => FetchFailure::Gone,
        };
        let hash = fetch.hash;
        connection.fetches.remove(&id);
        self.control.sample_failed(hash, failure, now_ms);
    }

    fn on_piece(&mut self, id: u64, bytes: &[u8]) {
        let Some(fetch) = self.live().and_then(|c| c.fetches.get_mut(&id)) else {
            return;
        };
        let Some(digest) = &mut fetch.digest else {
            return;
        };
        digest.update(bytes);
        let hash = fetch.hash;
        self.control.sample_piece(hash, bytes);
    }

    fn on_end(&mut self, now_ms: f64, id: u64, result: Result<(), &str>) {
        let Some(connection) = self.live() else {
            return;
        };
        let Some(Fetch { hash, digest }) = connection.fetches.remove(&id) else {
            return;
        };
        if result.is_err() {
            // The connection's own end may be what took the reply, so the failure waits for it.
            connection
                .unanswered
                .push_back((now_ms + NO_REPLY_GRACE_MS, hash));
            // What a body had brought is not played on in the meantime.
            if digest.is_some() {
                self.control.sample_cut_off(hash);
            }
        } else if digest.is_some_and(|digest| digest.finalize().as_slice() == hash.0) {
            // A file that cannot be decoded is counted: now, or as its slices are converted.
            let _ = self.control.sample_end(hash);
        } else {
            self.control.sample_failed(hash, FetchFailure::Gone, now_ms);
        }
    }

    /// Something arrived on the track itself.
    fn received(
        &mut self,
        link: &mut impl Link,
        now_ms: f64,
        take: impl FnOnce(&mut Self) -> Checked,
    ) -> Option<f64> {
        if let Some(connection) = self.live() {
            connection.last_recv_ms = now_ms;
            if take(self).is_err() {
                self.fail(link);
            }
        }
        self.settle(link, now_ms)
    }

    fn on_text(&mut self, text: &str, now_ms: f64) -> Checked {
        if text.is_empty() {
            return Ok(());
        }
        let Some(connection) = self.live() else {
            return Ok(());
        };
        if connection.ready.is_none() {
            return match decode_handshake(text)? {
                Handshake::Ready(ready) => {
                    self.on_ready(ready, now_ms);
                    Ok(())
                }
                Handshake::Error(error) => {
                    connection.error = Some(error);
                    Ok(())
                }
            };
        }
        if text.starts_with(ERROR_PREFIX) {
            connection.error = Some(decode_error(text)?);
            return Ok(());
        }
        match decode_host_text(text)? {
            HostText::Clock { c, h } => {
                // Says nothing of sound, and may come before the snapshot's routes.
                self.control.clock().reply(c, h, now_ms);
                Ok(())
            }
            HostText::Event { at, event } => {
                require(
                    connection.snapshot || matches!(event, HostEvent::AudioState { .. }),
                    "before-audio-state",
                )?;
                self.on_event(event, at.t, now_ms)
            }
        }
    }

    fn on_ready(&mut self, track: TrackReady, now_ms: f64) {
        self.backoff.opened();
        self.control.clock().reset(track.audio.clock_us, now_ms);
        let lanes = track.audio.lanes.iter().map(|lane| lane.id);
        let blocks = BlockContext::new(lanes, LANE_BLOCK_FRAMES);
        if let Some(connection) = self.live() {
            connection.ready = Some(Ready {
                blocks,
                tokens: track.rate.burst,
                tokens_at_ms: now_ms,
                last_send_ms: now_ms,
                flush_at_ms: None,
                // The first probe goes out at once.
                probe_at_ms: now_ms + super::CLOCK_PROBE_MS,
                probes: 1,
                track,
            });
            connection.outbox.push_back(Outgoing::Clock);
        }
    }

    fn on_event(&mut self, event: HostEvent, t_us: u64, now_ms: f64) -> Checked {
        let Some(connection) = self.connection.as_deref_mut() else {
            return Ok(());
        };
        // The mixer sees the Godot side's events, and judges there what ends the snapshot.
        let ends_snapshot = matches!(
            event,
            HostEvent::Groups { .. }
                | HostEvent::Cue(_)
                | HostEvent::TakeStart { .. }
                | HostEvent::TakeReady { .. }
                | HostEvent::TakeUnavailable { .. }
                | HostEvent::Lanes { .. }
        );
        if ends_snapshot {
            self.control.end_snapshot(now_ms);
        }
        match event {
            HostEvent::AudioState { godot, fmod } => {
                require(!connection.snapshot, "audio-state-twice")?;
                connection.snapshot = true;
                connection.bankset = fmod.as_ref().map(|fmod| fmod.bankset);
                connection.groups = fmod.map(|fmod| fmod.groups).unwrap_or_default();
                // Without Godot's side there is Master alone.
                let godot = godot.unwrap_or(GodotState {
                    buses: Vec::new(),
                    voices: Vec::new(),
                });
                self.control.godot_snapshot(&godot, t_us, now_ms)?;
                self.control.groups(&connection.groups, true);
                if let Some(bankset) = connection.bankset {
                    self.control.use_bankset(bankset);
                }
                let held = self.control.takes().ids();
                advertise(connection, true, &held);
                self.subscribe();
                let lanes = self
                    .live()
                    .map(|c| std::mem::take(&mut c.early_lanes))
                    .unwrap_or_default();
                for (lane, block) in lanes {
                    if let Some(connection) = self.live() {
                        connection.early_bytes -= block.len();
                    }
                    self.on_lane_block(lane, &block, now_ms)?;
                }
            }
            HostEvent::Groups { gains, snapshot } => {
                if snapshot {
                    connection.groups.clear();
                }
                connection
                    .groups
                    .extend(gains.iter().map(|(name, gain)| (name.clone(), *gain)));
                self.control.groups(&gains, snapshot);
                self.subscribe();
            }
            HostEvent::Cue(cue) => {
                if cue.kind != CueKind::Oneshot {
                    self.control.gate(&cue);
                } else {
                    require(connection.bankset.is_some(), "cue-without-bankset")?;
                    if !self.control.play_held(&cue) {
                        connection.cues.entry(cue.key_id).or_default().push(cue);
                    }
                }
            }
            HostEvent::TakeStart {
                key_id,
                stream,
                frames,
                bankset,
            } => {
                require(connection.bankset == Some(bankset), "take-bankset")?;
                let cues = connection.cues.remove(&key_id).unwrap_or_default();
                self.control.take_start(stream, key_id, frames, &cues)?;
                connection.abandoned.remove(&stream);
                connection.streams.insert(
                    stream,
                    TakeStream {
                        key_id,
                        complete: false,
                        ready: None,
                    },
                );
                for block in connection.early_takes.remove(&key_id).unwrap_or_default() {
                    if let Some(connection) = self.live() {
                        connection.early_bytes -= block.len();
                    }
                    self.on_take_block(key_id, &block)?;
                }
            }
            HostEvent::TakeReady {
                key_id,
                stream,
                hash,
            } => {
                if connection.abandoned.contains(&stream) {
                    return Ok(());
                }
                let take = connection
                    .streams
                    .get_mut(&stream)
                    .filter(|take| take.key_id == key_id)
                    .ok_or(ProtocolError("take-ready"))?;
                // The last block comes on a stream of its own, so it may still be on its way.
                if take.complete {
                    self.finish_take(stream, key_id, hash)?;
                } else {
                    // A WebSocket's one ordered channel has already brought the last block.
                    require(!self.websocket, "take-ready")?;
                    take.ready = Some(hash);
                }
            }
            HostEvent::TakeUnavailable { key_id, .. } => self.abandon(key_id),
            HostEvent::Lanes { lanes } => {
                for lane in lanes {
                    if lane.state != LaneState::On {
                        self.control.lane_stop(lane.lane.id);
                    }
                }
            }
            event => self.control.godot_event(&event, t_us, now_ms)?,
        }
        Ok(())
    }

    /// Wants the lanes whose group can be heard, and stops the others.
    fn subscribe(&mut self) {
        let Some(connection) = self.connection.as_deref_mut() else {
            return;
        };
        let Some(ready) = &connection.ready else {
            return;
        };
        let groups = &connection.groups;
        let wanted: Vec<u8> = ready
            .track
            .audio
            .lanes
            .iter()
            .filter(|lane| groups.get(&lane.group).is_none_or(|gain| *gain > 0.0))
            .map(|lane| lane.id)
            .collect();
        if wanted == connection.lanes {
            return;
        }
        for id in &connection.lanes {
            if !wanted.contains(id) {
                self.control.lane_stop(*id);
            }
        }
        connection.lanes.clone_from(&wanted);
        connection.outbox.push_back(Outgoing::Lanes(wanted));
    }

    fn finish_take(&mut self, stream: u32, key_id: KeyId, hash: Sha256Hex) -> Checked {
        let finished = self.control.take_ready(stream, key_id, hash)?;
        let Some(connection) = self.connection.as_deref_mut() else {
            return Ok(());
        };
        connection.streams.remove(&stream);
        // A take that was not kept is never listed, so the host sends it again.
        if finished.kept {
            advertise(connection, false, &[key_id]);
        }
        let cues = connection.cues.remove(&key_id).unwrap_or_default();
        if let Some(take) = &finished.take {
            for cue in &cues {
                self.control.play(take, cue);
            }
        }
        Ok(())
    }

    /// `take-unavailable`: drops the cues waiting for the key's take, and ends the takes of it
    /// that have started. Blocks still waiting for a `take-start` stay: the texts are ordered
    /// and `take-start` precedes its media, so they are a later take's.
    fn abandon(&mut self, key_id: KeyId) {
        let Some(connection) = self.connection.as_deref_mut() else {
            return;
        };
        connection.cues.remove(&key_id);
        let mut streams: Vec<u32> = connection
            .streams
            .iter()
            .filter(|(_, take)| take.key_id == key_id)
            .map(|(stream, _)| *stream)
            .collect();
        streams.sort_unstable();
        for stream in streams {
            connection.streams.remove(&stream);
            connection.abandoned.insert(stream);
            self.control.take_abort(stream);
        }
    }

    fn on_binary(&mut self, bytes: &[u8], now_ms: f64) -> Checked {
        // Borrowed from its field alone, so that the control side stays free.
        let live = self.connection.as_deref_mut();
        let Some(connection) = live.filter(|connection| connection.closing.is_none()) else {
            return Ok(());
        };
        let ready = connection.ready.as_ref().filter(|_| connection.snapshot);
        let ready = ready.ok_or(ProtocolError("before-audio-state"))?;
        let block = decode_block(bytes, &ready.blocks)?;
        if block.header.kind == BlockKind::Lane {
            return self.on_lane_block(block.header.lane, bytes, now_ms);
        }
        let stream = block.header.stream;
        if !connection.abandoned.contains(&stream) {
            let take = connection.streams.get(&stream);
            let key_id = take.ok_or(ProtocolError("take-unknown"))?.key_id;
            self.append_take_block(key_id, &block)?;
        }
        self.credit(bytes.len());
        Ok(())
    }

    /// Counts a take's message as handled, for the host to send more, and acknowledges each
    /// step of them.
    fn credit(&mut self, bytes: usize) {
        let Some(connection) = self.connection.as_deref_mut() else {
            return;
        };
        if !self.websocket {
            return;
        }
        connection.take_bytes += bytes as u64;
        if connection.take_bytes - connection.acked_take_bytes >= ACK_STEP_BYTES {
            connection.acked_take_bytes = connection.take_bytes;
            let ack = Outgoing::Ack(connection.take_bytes);
            connection.outbox.push_back(ack);
        }
    }

    fn on_take_block(&mut self, key_id: KeyId, bytes: &[u8]) -> Checked {
        // Borrowed from its field alone, so that the control side stays free.
        let live = self.connection.as_deref_mut();
        let Some(connection) = live.filter(|connection| connection.closing.is_none()) else {
            return Ok(());
        };
        let Some(ready) = connection.ready.as_ref().filter(|_| connection.snapshot) else {
            hold_early(connection, bytes.len())?;
            connection
                .early_takes
                .entry(key_id)
                .or_default()
                .push(bytes.to_vec());
            return Ok(());
        };
        let block = decode_block(bytes, &ready.blocks)?;
        require(block.header.kind == BlockKind::Take, "take-kind")?;
        let stream = block.header.stream;
        if connection.abandoned.contains(&stream) {
            return Ok(());
        }
        if !connection.streams.contains_key(&stream) {
            // Its `take-start` is still on its way.
            hold_early(connection, bytes.len())?;
            connection
                .early_takes
                .entry(key_id)
                .or_default()
                .push(bytes.to_vec());
            return Ok(());
        }
        self.append_take_block(key_id, &block)
    }

    /// A block of a take that has started, for the key it came under.
    fn append_take_block(&mut self, key_id: KeyId, block: &Block) -> Checked {
        let stream = block.header.stream;
        let live = self.connection.as_deref_mut();
        let take = live.and_then(|connection| connection.streams.get_mut(&stream));
        let Some(take) = take else {
            return Ok(());
        };
        require(take.key_id == key_id, "take-key")?;
        self.control.take_block(block)?;
        if block.header.flags & FLAG_LAST != 0 {
            take.complete = true;
            if let Some(hash) = take.ready.take() {
                self.finish_take(stream, key_id, hash)?;
            }
        }
        Ok(())
    }

    fn on_lane_block(&mut self, lane: u8, bytes: &[u8], now_ms: f64) -> Checked {
        // Borrowed from its field alone, so that the control side stays free.
        let live = self.connection.as_deref_mut();
        let Some(connection) = live.filter(|connection| connection.closing.is_none()) else {
            return Ok(());
        };
        let Some(ready) = connection.ready.as_ref().filter(|_| connection.snapshot) else {
            hold_early(connection, bytes.len())?;
            connection.early_lanes.push((lane, bytes.to_vec()));
            return Ok(());
        };
        let block = decode_block(bytes, &ready.blocks)?;
        require(
            block.header.kind == BlockKind::Lane && block.header.lane == lane,
            "lane",
        )?;
        let entry = ready
            .track
            .audio
            .lanes
            .iter()
            .find(|entry| entry.id == lane);
        let entry = entry.ok_or(ProtocolError("lane-unannounced"))?;
        if connection.lanes.contains(&lane) {
            self.control.lane_block(&block, entry, now_ms)?;
        } else {
            // Sent before the host heard that the lane is not wanted.
            self.control
                .lane_dropped(lane, block.header.stream, block.header.block);
        }
        Ok(())
    }
}

/// Counts media that has to wait, and refuses more than the limit.
fn hold_early(connection: &mut Connection, bytes: usize) -> Checked {
    connection.early_bytes += bytes;
    require(
        connection.early_bytes <= EARLY_MEDIA_MAX_BYTES,
        "early-media",
    )
}

/// Lists takes in `have`: all of them after a snapshot, with `reset`, else the new ones.
fn advertise(connection: &mut Connection, reset: bool, ids: &[KeyId]) {
    let Some(bankset) = connection.bankset else {
        return;
    };
    if reset {
        connection.advertised.clear();
    }
    let mut added = Vec::new();
    for id in ids {
        if connection.advertised.len() == TAKES_MAX {
            break;
        }
        if connection.advertised.insert(*id) {
            added.push(*id);
        }
    }
    if added.is_empty() {
        if reset {
            connection.outbox.push_back(Outgoing::Have {
                bankset,
                key_ids: added,
                reset,
            });
        }
        return;
    }
    for (at, chunk) in added.chunks(HAVE_MAX_IDS).enumerate() {
        connection.outbox.push_back(Outgoing::Have {
            bankset,
            key_ids: chunk.to_vec(),
            reset: reset && at == 0,
        });
    }
}
