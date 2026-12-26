// Adapted from sts2-couch-coop sampleBuses.ts, itself ported from Godot 4.5.1
// platform/web/js/libs/library_godot_audio.js (Bus); copyright 2014-present Godot Engine
// contributors, 2007-2014 Juan Linietsky and Ariel Manzur, MIT.
//! Godot's sample buses. A bus only scales, so each comes down to one gain from its input to
//! the output: the product along its send chain.

use std::sync::Arc;

use crate::{require, BusOp, BusState, ProtocolError};

/// Buses a graph holds. The protocol states no bound; a host past this one is refused.
pub const BUSES_MAX: usize = 256;
/// Master keeps this id and index 0.
const MASTER: u32 = 0;

/// The gain from one bus to the output, by the bus's id.
#[derive(Debug, Clone, Copy, PartialEq)]
pub(crate) struct BusGain {
    pub id: u32,
    pub gain: f64,
}

/// The gain of bus `id` in a table ordered by id, whose first entry is Master. A bus that is
/// gone plays through Master.
pub(crate) fn bus_gain(table: &[BusGain], id: u32) -> f64 {
    match table.binary_search_by_key(&id, |bus| bus.id) {
        Ok(at) => table[at].gain,
        Err(_) => table.first().map_or(1.0, |master| master.gain),
    }
}

#[derive(Debug, Clone, Copy)]
struct Bus {
    /// Stays with the bus when indices shift.
    id: u32,
    volume_db: f64,
    mute: bool,
    /// The destination bus, or the output.
    send: Option<u32>,
}

#[derive(Debug)]
pub(crate) struct Buses {
    /// In bus-index order.
    list: Vec<Bus>,
    solo: Option<u32>,
    next_id: u32,
}

impl Default for Buses {
    fn default() -> Self {
        Self {
            list: vec![Bus {
                id: MASTER,
                volume_db: 0.0,
                mute: false,
                send: None,
            }],
            solo: None,
            next_id: MASTER + 1,
        }
    }
}

impl Buses {
    fn make(&mut self) -> Bus {
        let id = self.next_id;
        // Ids are not reused: a route that outlives its bus must not find another one.
        self.next_id = self.next_id.wrapping_add(1).max(MASTER + 1);
        Bus {
            id,
            volume_db: 0.0,
            mute: false,
            send: None,
        }
    }

    /// The position of bus `index`, where -1 means Master.
    fn at(&self, index: i64) -> Result<usize, ProtocolError> {
        if index == -1 {
            return Ok(0);
        }
        usize::try_from(index)
            .ok()
            .filter(|at| *at < self.list.len())
            .ok_or(ProtocolError("bus"))
    }

    /// The id a route to bus `index` keeps.
    pub fn id(&self, index: i64) -> Result<u32, ProtocolError> {
        Ok(self.list[self.at(index)?].id)
    }

    fn target(&self, index: i64) -> Result<Option<u32>, ProtocolError> {
        Ok(match index {
            -1 => None,
            index => Some(self.id(index)?),
        })
    }

    /// Replaces the graph with `audio-state`'s.
    pub fn snapshot(&mut self, states: &[BusState]) -> Result<(), ProtocolError> {
        require(states.len() <= BUSES_MAX, "bus-count")?;
        require(
            states.first().is_none_or(|master| master.send == -1),
            "send",
        )?;
        let next_id = self.next_id;
        *self = Self {
            next_id,
            ..Self::default()
        };
        while self.list.len() < states.len() {
            let bus = self.make();
            self.list.push(bus);
        }
        for (at, state) in states.iter().enumerate() {
            let send = self.target(state.send)?;
            let bus = &mut self.list[at];
            bus.volume_db = state.volume_db;
            bus.mute = state.mute;
            bus.send = send;
            if state.solo {
                self.solo = Some(bus.id);
            }
        }
        Ok(())
    }

    /// One `bus` message.
    pub fn command(&mut self, bus: i64, op: &BusOp) -> Result<(), ProtocolError> {
        require(bus >= 0 || *op == BusOp::Add, "bus")?;
        let count = self.list.len();
        match *op {
            BusOp::Count(wanted) => {
                let wanted = usize::try_from(wanted)
                    .ok()
                    .filter(|wanted| (1..=BUSES_MAX).contains(wanted))
                    .ok_or(ProtocolError("bus-count"))?;
                while self.list.len() > wanted {
                    self.remove(self.list.len() - 1);
                }
                while self.list.len() < wanted {
                    let new = self.make();
                    self.list.push(new);
                }
            }
            BusOp::Add => {
                require(count < BUSES_MAX, "bus-count")?;
                let at = match bus {
                    -1 => count,
                    at => usize::try_from(at)
                        .ok()
                        .filter(|at| *at <= count)
                        .ok_or(ProtocolError("bus"))?
                        .max(1),
                };
                let new = self.make();
                self.list.insert(at, new);
            }
            BusOp::Remove => {
                let at = self.at(bus)?;
                require(at >= 1, "bus")?;
                self.remove(at);
            }
            BusOp::Move(to) => {
                let from = self.at(bus)?;
                require(from >= 1, "bus")?;
                if to == bus {
                    return Ok(());
                }
                // Positions count the list before the bus leaves it.
                let to = match to {
                    -1 => count - 1,
                    to => {
                        let to = usize::try_from(to)
                            .ok()
                            .filter(|to| (1..=count).contains(to))
                            .ok_or(ProtocolError("bus"))?;
                        if to > from {
                            to - 1
                        } else {
                            to
                        }
                    }
                };
                let moved = self.list.remove(from);
                self.list.insert(to, moved);
            }
            BusOp::Send(to) => {
                let at = self.at(bus)?;
                require(at != 0 || to == -1, "send")?;
                self.list[at].send = self.target(to)?;
            }
            BusOp::VolumeDb(volume_db) => {
                let at = self.at(bus)?;
                self.list[at].volume_db = volume_db;
            }
            BusOp::Mute(mute) => {
                let at = self.at(bus)?;
                self.list[at].mute = mute;
            }
            BusOp::Solo(solo) => {
                let id = self.list[self.at(bus)?].id;
                if solo {
                    self.solo = Some(id);
                } else if self.solo == Some(id) {
                    self.solo = None;
                }
            }
        }
        Ok(())
    }

    fn remove(&mut self, at: usize) {
        let gone = self.list.remove(at).id;
        if self.solo == Some(gone) {
            self.solo = None;
        }
        for bus in &mut self.list {
            if bus.send == Some(gone) {
                bus.send = None;
            }
        }
    }

    /// One bus's own factor: its volume, mute and the solo that silences every other bus.
    fn own_gain(&self, bus: &Bus) -> f64 {
        if bus.mute || self.solo.is_some_and(|solo| solo != bus.id) {
            return 0.0;
        }
        10f64.powf(bus.volume_db / 20.0).min(f64::from(f32::MAX))
    }

    /// Every bus's gain to the output, ordered by id. Buses whose sends form a loop are
    /// silent, as a WebAudio cycle is.
    pub fn gains(&self) -> Arc<[BusGain]> {
        let mut gains: Vec<BusGain> = self
            .list
            .iter()
            .map(|bus| {
                let mut gain = 1.0;
                let mut next = Some(bus);
                let mut steps = 0;
                while let Some(bus) = next {
                    steps += 1;
                    if steps > self.list.len() {
                        gain = 0.0;
                        break;
                    }
                    gain = (gain * self.own_gain(bus)).min(f64::from(f32::MAX));
                    next = bus
                        .send
                        .and_then(|send| self.list.iter().find(|other| other.id == send));
                }
                BusGain { id: bus.id, gain }
            })
            .collect();
        gains.sort_unstable_by_key(|bus| bus.id);
        gains.into()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ids(buses: &Buses) -> Vec<u32> {
        buses.list.iter().map(|bus| bus.id).collect()
    }

    /// Master and buses 1 to 4, whose ids are their first indices.
    fn five() -> Buses {
        let mut buses = Buses::default();
        buses.command(0, &BusOp::Count(5)).unwrap();
        assert_eq!(ids(&buses), [0, 1, 2, 3, 4]);
        buses
    }

    /// The order each command leaves, by the spec's table. A route keeps the id, so it follows
    /// its bus to the new index.
    #[test]
    fn indices_shift_as_the_spec_says() {
        for (bus, op, want) in [
            (0, BusOp::Count(3), &[0, 1, 2][..]),
            (0, BusOp::Count(7), &[0, 1, 2, 3, 4, 5, 6]),
            (2, BusOp::Add, &[0, 1, 5, 2, 3, 4]),
            (5, BusOp::Add, &[0, 1, 2, 3, 4, 5]),
            (-1, BusOp::Add, &[0, 1, 2, 3, 4, 5]),
            // Master stays first.
            (0, BusOp::Add, &[0, 5, 1, 2, 3, 4]),
            (2, BusOp::Remove, &[0, 1, 3, 4]),
            // Positions count the list before the bus leaves it: forwards lands one short.
            (1, BusOp::Move(3), &[0, 2, 1, 3, 4]),
            (3, BusOp::Move(1), &[0, 3, 1, 2, 4]),
            (1, BusOp::Move(-1), &[0, 2, 3, 4, 1]),
            (1, BusOp::Move(5), &[0, 2, 3, 4, 1]),
            (2, BusOp::Move(2), &[0, 1, 2, 3, 4]),
        ] {
            let mut buses = five();
            buses.command(bus, &op).unwrap();
            assert_eq!(ids(&buses), want, "{bus} {op:?}");
            for (index, id) in want.iter().enumerate() {
                assert_eq!(buses.id(index as i64), Ok(*id));
            }
        }
    }

    #[test]
    fn an_index_out_of_range_is_refused() {
        for (bus, op) in [
            (5, BusOp::Remove),
            (0, BusOp::Remove),
            (-1, BusOp::Remove),
            (6, BusOp::Add),
            (-2, BusOp::Add),
            (0, BusOp::Move(1)),
            (5, BusOp::Move(1)),
            (1, BusOp::Move(0)),
            (1, BusOp::Move(6)),
            (5, BusOp::Send(0)),
            (1, BusOp::Send(5)),
            (0, BusOp::Send(1)),
            (5, BusOp::VolumeDb(0.0)),
            (5, BusOp::Mute(true)),
            (5, BusOp::Solo(true)),
            (0, BusOp::Count(0)),
            (0, BusOp::Count(BUSES_MAX as u64 + 1)),
        ] {
            assert!(five().command(bus, &op).is_err(), "{bus} {op:?}");
        }
        let mut full = five();
        full.command(0, &BusOp::Count(BUSES_MAX as u64)).unwrap();
        assert!(full.command(-1, &BusOp::Add).is_err());
        assert_eq!(five().id(-1), Ok(0));
        assert!(five().id(5).is_err() && five().id(-2).is_err());
    }

    #[test]
    fn a_gain_is_the_product_along_the_sends() {
        let mut buses = five();
        for (bus, op) in [
            (0, BusOp::VolumeDb(-20.0)),
            (1, BusOp::VolumeDb(-20.0)),
            (1, BusOp::Send(0)),
            (2, BusOp::Send(1)),
            (3, BusOp::Mute(true)),
            (3, BusOp::Send(0)),
        ] {
            buses.command(bus, &op).unwrap();
        }
        let gain = |buses: &Buses, id| bus_gain(&buses.gains(), id);
        for (id, want) in [(0, 0.1), (1, 0.01), (2, 0.01), (3, 0.0), (4, 1.0)] {
            assert!((gain(&buses, id) - want).abs() < 1e-12, "bus {id}");
        }
        // A bus that is gone plays through Master, as does a send to one.
        buses.command(1, &BusOp::Remove).unwrap();
        assert!((gain(&buses, 1) - 0.1).abs() < 1e-12);
        assert!((gain(&buses, 2) - 1.0).abs() < 1e-12);
        // A send loop is silent.
        buses.command(1, &BusOp::Send(3)).unwrap();
        buses.command(3, &BusOp::Send(1)).unwrap();
        assert_eq!(gain(&buses, 2), 0.0);
        // A solo silences every other bus, Master included.
        let mut buses = five();
        buses.command(2, &BusOp::Solo(true)).unwrap();
        assert_eq!(gain(&buses, 2), 1.0);
        assert_eq!(gain(&buses, 1), 0.0);
        buses.command(2, &BusOp::Solo(false)).unwrap();
        assert_eq!(gain(&buses, 1), 1.0);
    }
}
