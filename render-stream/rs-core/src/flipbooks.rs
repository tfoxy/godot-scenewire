//! /22 flip-book metadata and references to the associated host transaction.
use std::{collections::HashMap, sync::Arc};

use crate::{
    json::Value,
    meta::Ck,
    state::{Command, Id, ResolvedState},
    wire::Error,
};

const MAX_FRAMES: usize = 64;

#[derive(Debug, PartialEq)]
pub struct Frame {
    pub texture: Id,
    pub source: [f32; 4],
    pub destination: [f32; 4],
}

#[derive(Debug, PartialEq)]
pub struct Begin {
    pub id: i64,
    pub item: Id,
    pub command: usize,
    pub begin_us: i64,
    pub fps: f64,
    pub looping: bool,
    pub frames: Vec<Frame>,
}

#[derive(Debug, PartialEq)]
pub enum Event {
    Begin(Arc<Begin>),
    Cancel(i64),
}

#[derive(Debug, PartialEq)]
pub struct Record {
    pub seq: i64,
    pub frame: i64,
    pub time: i64,
    pub events: Vec<Event>,
}

fn integer(ck: &Ck, value: Value, minimum: i64) -> Option<i64> {
    ck.int_ge(value, minimum)
        .filter(|&n| n <= crate::tweens::MAX_INT)
}

fn check_frame(ck: &Ck, row: Value) -> Result<Frame, Error> {
    let error = || {
        Error::new(
            "flipbook-frames",
            "invalid flipbook frame row, source or destination rectangle",
        )
    };
    let [texture, sx, sy, sw, sh, dx, dy, dw, dh] = ck.arr(row).ok_or_else(error)? else {
        return Err(error());
    };
    let texture = ck.id1(*texture).ok_or_else(error)?;
    let rect = |values: [&Value; 4]| {
        let mut bounds = [0.0; 4];
        for (out, &value) in bounds.iter_mut().zip(values) {
            *out = ck.doc.as_num(value).ok_or_else(error)? as f32;
            if !out.is_finite() {
                return Err(error());
            }
        }
        if bounds[2] <= 0.0 || bounds[3] <= 0.0 {
            return Err(error());
        }
        Ok(bounds)
    };
    Ok(Frame {
        texture,
        source: rect([sx, sy, sw, sh])?,
        destination: rect([dx, dy, dw, dh])?,
    })
}

fn check_event(ck: &mut Ck, event: Value, time: i64) -> Result<Event, Error> {
    const CANCEL: &[&str] = &["op", "flipbook_id"];
    const BEGIN: &[&str] = &[
        "op",
        "flipbook_id",
        "item",
        "command",
        "begin_us",
        "fps",
        "loop",
        "frames",
    ];
    let begin = match ck.doc.get(event, "op").and_then(|op| ck.string(op)) {
        Some(b"begin") => true,
        Some(b"cancel") => false,
        _ => return Err(ck.schema("invalid flipbook op")),
    };
    let f = ck
        .fields(event, if begin { BEGIN } else { CANCEL })
        .ok_or_else(|| ck.schema("flipbook event has the wrong keys or order"))?;
    let id = ck
        .doc
        .as_str(f.at(1))
        .and_then(|text| text.parse::<i64>().ok().filter(|id| id.to_string() == text))
        .ok_or_else(|| ck.schema("invalid flipbook_id"))?;
    if !begin {
        return Ok(Event::Cancel(id));
    }
    let item = ck
        .id1(f.at(2))
        .ok_or_else(|| ck.schema("invalid flipbook item id"))?;
    let command = integer(ck, f.at(3), 0)
        .and_then(|n| usize::try_from(n).ok())
        .ok_or_else(|| Error::new("flipbook-target", "invalid command index"))?;
    let begin_us = integer(ck, f.at(4), 0).ok_or_else(|| ck.schema("invalid flipbook begin_us"))?;
    if begin_us > time {
        return Err(Error::new(
            "flipbook-time",
            "begin_us follows its associated frame",
        ));
    }
    let fps = ck
        .doc
        .as_num(f.at(5))
        .filter(|&fps| fps > 0.0 && fps <= 120.0)
        .ok_or_else(|| Error::new("flipbook-fps", "fps must be finite and in (0, 120]"))?;
    let looping = ck
        .boolean(f.at(6))
        .ok_or_else(|| ck.schema("flipbook loop must be boolean"))?;
    let frames = ck
        .arr(f.at(7))
        .filter(|rows| (1..=MAX_FRAMES).contains(&rows.len()))
        .ok_or_else(|| Error::new("flipbook-frames", "flipbook must have 1 to 64 frames"))?
        .iter()
        .map(|&row| check_frame(ck, row))
        .collect::<Result<_, _>>()?;
    Ok(Event::Begin(Arc::new(Begin {
        id,
        item,
        command,
        begin_us,
        fps,
        looping,
        frames,
    })))
}

pub(crate) fn check_record(ck: &mut Ck, meta: Value) -> Result<Record, Error> {
    let f = ck
        .fields(meta, &["type", "seq", "frame", "t_us", "events", "blocks"])
        .ok_or_else(|| ck.schema("flipbook record has the wrong keys or order"))?;
    let seq = integer(ck, f.at(1), 1).ok_or_else(|| ck.schema("invalid flipbook seq"))?;
    let frame = integer(ck, f.at(2), 1).ok_or_else(|| ck.schema("invalid flipbook frame"))?;
    let time = integer(ck, f.at(3), 0).ok_or_else(|| ck.schema("invalid flipbook t_us"))?;
    if ck.arr(f.at(5)) != Some(&[]) {
        return Err(ck.schema("flipbook has no blocks"));
    }
    let events = ck
        .arr(f.at(4))
        .filter(|events| !events.is_empty())
        .ok_or_else(|| ck.schema("flipbook events must be a nonempty array"))?
        .iter()
        .map(|&event| check_event(ck, event, time))
        .collect::<Result<_, _>>()?;
    Ok(Record {
        seq,
        frame,
        time,
        events,
    })
}

#[derive(Clone)]
struct Live {
    begin: Arc<Begin>,
    content_version: i64,
}

pub(crate) struct Validation {
    pub pending: Option<Box<Record>>,
    pub ready: Option<Box<Record>>,
    live: HashMap<i64, Live>,
}

impl Validation {
    pub fn new() -> Self {
        Self {
            pending: None,
            ready: None,
            live: HashMap::new(),
        }
    }

    pub fn reset(&mut self) {
        self.pending = None;
        self.ready = None;
        self.live.clear();
    }

    pub fn begins(&self) -> impl Iterator<Item = &Arc<Begin>> {
        self.live.values().map(|live| &live.begin)
    }

    pub fn transaction(&mut self, state: &ResolvedState, full: bool) -> Result<(), Error> {
        let Some(record) = &self.pending else {
            // First check references without changing the registry. A failed transaction rolls back.
            if full {
                self.live.clear();
            } else {
                for live in self.live.values().filter(|live| still_live(live, state)) {
                    check_textures(&live.begin, state)?;
                }
                self.live.retain(|_, live| still_live(live, state));
            }
            self.ready = None;
            return Ok(());
        };
        let mut next = if full {
            HashMap::new()
        } else {
            let mut next = self.live.clone();
            next.retain(|_, live| still_live(live, state));
            next
        };
        for event in &record.events {
            match event {
                Event::Cancel(id) => {
                    next.remove(id);
                }
                Event::Begin(begin) => {
                    let item = state
                        .items
                        .get(&begin.item)
                        .ok_or_else(|| Error::new("flipbook-target", "flipbook item missing"))?;
                    if !matches!(
                        item.commands.list.get(begin.command),
                        Some(Command::TextureRect { .. } | Command::TextureRectRegion { .. })
                    ) {
                        return Err(Error::new(
                            "flipbook-target",
                            "flipbook target is not a texture rect",
                        ));
                    }
                    check_textures(begin, state)?;
                    if next
                        .get(&begin.id)
                        .is_some_and(|live| live.begin.item != begin.item)
                    {
                        return Err(Error::new(
                            "flipbook-id",
                            "live flipbook ID belongs to another item",
                        ));
                    }
                    next.retain(|_, live| live.begin.item != begin.item);
                    next.insert(
                        begin.id,
                        Live {
                            begin: Arc::clone(begin),
                            content_version: item.content_version,
                        },
                    );
                }
            }
        }
        for live in next.values() {
            check_textures(&live.begin, state)?;
        }
        self.live = next;
        self.ready = self.pending.take();
        Ok(())
    }
}

fn still_live(live: &Live, state: &ResolvedState) -> bool {
    state
        .items
        .get(&live.begin.item)
        .is_some_and(|item| item.content_version == live.content_version)
}

fn check_textures(begin: &Begin, state: &ResolvedState) -> Result<(), Error> {
    for frame in &begin.frames {
        if !state.textures.contains_key(&frame.texture) {
            return Err(Error::new(
                "flipbook-texture",
                format!("flipbook texture {} missing", frame.texture),
            ));
        }
    }
    Ok(())
}
