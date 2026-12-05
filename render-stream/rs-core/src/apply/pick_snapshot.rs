//! Point-free picking data. The two buffers are walked in lockstep.
//!
//! The u32 header is [order (0 drawn, 1 tree), ratio_x_lo, ratio_x_hi, ratio_y_lo, ratio_y_hi].
//! The ratio words preserve the f64 backing/presentation ratios used at the browser boundary.
//! Geometry and the pick itself stay f32. An affine is six floats in Godot column order;
//! a rect is [x, y, width, height]. Inverses are computed before writing the buffers.
//!
//! Tree records:
//! - CLIP [0, u32 words to skip, f32 words to skip] and [inverse, rect]. The skip starts after
//!   this record and skips its descendants only. The clipping item's own candidate follows.
//! - CAND [1, id, mapping] and [inverse, rect, mapping floats].
//!
//! Drawn records have [id, filter (0 unset, 1 input, 2 ignore), has_scissor, mapping,
//! ancestor_count, ...input_ancestors] and [scissor if present, inverse, rect, mapping floats].
//! Ancestors are proper ancestors, nearest first. An IGNORE record with an input ancestor ends
//! with another mapping word and its floats for the nearest ancestor, which can be undrawn.
//!
//! A mapping word is 0 for passthrough, 1 for an affine inverse (six floats), 2 for singular.
//! A singular mapping still represents a hit but cannot return a game-space point.

use std::ops::ControlFlow;

use super::geom::{self, Rect, Xform};
use super::overrides::{
    contains_rect, override_inverse, parent_item, scissor_misses, visit_tree, OverrideInverse,
    PickGeometry, PickOrder, PickSource, PickVisitor, HIT_IGNORE, HIT_INPUT,
};
use super::Applier;
use crate::state::{Id, ResolvedState};

const CLIP: u32 = 0;
const CAND: u32 = 1;
const HEADER_WORDS: usize = 5;

/// An owned snapshot. A point walk uses only these buffers and never queries the live scene.
pub struct PickSnapshot {
    u32s: Vec<u32>,
    f32s: Vec<f32>,
}

impl PickSnapshot {
    pub fn empty(order: PickOrder) -> Self {
        let mut snapshot = Self {
            u32s: vec![u32::from(order == PickOrder::Tree), 0, 0, 0, 0],
            f32s: Vec::new(),
        };
        snapshot.set_ratio([1.0, 1.0]);
        snapshot
    }

    pub fn build(applier: &Applier, state: &ResolvedState) -> Self {
        if applier.effective_pick_order() == PickOrder::Tree {
            return Self::build_tree(applier, state);
        }
        let mut builder = Builder::new(applier, state, PickOrder::Drawn);
        let _ = applier.visit_drawn(&mut builder);
        builder.snapshot
    }

    /// Use the same GUI tree walk as sources that do their own drawing.
    pub fn build_tree(source: &impl PickSource, state: &ResolvedState) -> Self {
        let mut builder = Builder::new(source, state, PickOrder::Tree);
        let _ = visit_tree(source, state, &mut builder);
        builder.snapshot
    }

    pub fn set_ratio(&mut self, [x, y]: [f64; 2]) {
        let x = x.to_bits();
        let y = y.to_bits();
        self.u32s[1..HEADER_WORDS].copy_from_slice(&[
            x as u32,
            (x >> 32) as u32,
            y as u32,
            (y >> 32) as u32,
        ]);
    }

    pub fn buffers(&self) -> (&[u32], &[f32]) {
        (&self.u32s, &self.f32s)
    }

    /// Compare the exact stored bits, including signed zero and precomputed non-finite values.
    pub fn same_buffers(&self, other: &Self) -> bool {
        self.u32s == other.u32s
            && self.f32s.len() == other.f32s.len()
            && self
                .f32s
                .iter()
                .zip(&other.f32s)
                .all(|(a, b)| a.to_bits() == b.to_bits())
    }

    /// Pick in core coordinates, before any presentation-to-backing conversion.
    pub fn at(&self, x: f32, y: f32) -> Option<(Option<Id>, [f32; 2])> {
        let point = [x, y];
        let mut cursor = Cursor {
            words: &self.u32s[HEADER_WORDS..],
            floats: &self.f32s,
        };
        let hit = if self.u32s[0] == 1 {
            cursor.pick_tree(point)
        } else {
            cursor.pick_drawn(point)
        };
        match hit {
            Some((id, mapping)) => mapping.map(point).map(|p| (Some(id), p)),
            None => Some((None, point)),
        }
    }
}

/// The last buffers held for an ABI caller. An identical rebuild retains their addresses.
#[derive(Default)]
pub struct PickSnapshotCache(Option<PickSnapshot>);

impl PickSnapshotCache {
    pub fn update(&mut self, next: PickSnapshot) -> (&PickSnapshot, bool) {
        let unchanged = self.0.as_ref().is_some_and(|last| last.same_buffers(&next));
        if !unchanged {
            self.0 = Some(next);
        }
        (self.0.as_ref().unwrap(), unchanged)
    }
}

struct Builder<'a, S> {
    source: &'a S,
    state: &'a ResolvedState,
    order: PickOrder,
    snapshot: PickSnapshot,
    clips: Vec<(usize, usize)>,
    scissor: Option<Rect>,
}

impl<'a, S: PickSource> Builder<'a, S> {
    fn new(source: &'a S, state: &'a ResolvedState, order: PickOrder) -> Self {
        Self {
            source,
            state,
            order,
            snapshot: PickSnapshot::empty(order),
            clips: Vec::new(),
            scissor: None,
        }
    }

    fn geometry(&mut self, geometry: PickGeometry) {
        self.snapshot
            .f32s
            .extend(geom::affine_inverse(&geometry.xform));
        self.snapshot.f32s.extend(geometry.rect);
    }

    fn mapping(&mut self, id: Id) {
        let code = match override_inverse(self.source, self.state, id) {
            OverrideInverse::None => 0,
            OverrideInverse::Affine(inverse) => {
                self.snapshot.f32s.extend(inverse);
                1
            }
            OverrideInverse::Singular => 2,
        };
        self.snapshot.u32s.push(code);
    }

    fn drawn_candidate(&mut self, id: Id, geometry: PickGeometry) {
        let filter = self.source.hit_filter(id).unwrap_or(0);
        self.snapshot
            .u32s
            .extend([id, u32::from(filter), u32::from(self.scissor.is_some())]);
        if let Some(rect) = self.scissor {
            self.snapshot.f32s.extend(rect);
        }
        self.geometry(geometry);
        self.mapping(id);

        let count_at = self.snapshot.u32s.len();
        self.snapshot.u32s.push(0);
        let mut parent = parent_item(self.state, id);
        for _ in 0..self.state.items.len() {
            let Some(id) = parent else { break };
            if self.source.hit_filter(id) == Some(HIT_INPUT) {
                self.snapshot.u32s.push(id);
            }
            parent = parent_item(self.state, id);
        }
        let count = self.snapshot.u32s.len() - count_at - 1;
        self.snapshot.u32s[count_at] = count as u32;
        if filter == HIT_IGNORE && count != 0 {
            self.mapping(self.snapshot.u32s[count_at + 1]);
        }
    }
}

impl<S: PickSource> PickVisitor for Builder<'_, S> {
    fn candidate(&mut self, id: Id, geometry: PickGeometry) -> ControlFlow<Id> {
        match self.order {
            PickOrder::Tree => {
                self.snapshot.u32s.extend([CAND, id]);
                self.geometry(geometry);
                self.mapping(id);
            }
            PickOrder::Drawn => self.drawn_candidate(id, geometry),
        }
        ControlFlow::Continue(())
    }

    fn scissor(&mut self, rect: Option<Rect>) -> bool {
        self.scissor = rect;
        true
    }

    fn clip(&mut self, geometry: PickGeometry) -> bool {
        self.snapshot.u32s.extend([CLIP, 0, 0]);
        self.geometry(geometry);
        self.clips
            .push((self.snapshot.u32s.len(), self.snapshot.f32s.len()));
        true
    }

    fn end_clip(&mut self) {
        let (words, floats) = self.clips.pop().unwrap();
        self.snapshot.u32s[words - 2] = (self.snapshot.u32s.len() - words) as u32;
        self.snapshot.u32s[words - 1] = (self.snapshot.f32s.len() - floats) as u32;
    }
}

struct Cursor<'a> {
    words: &'a [u32],
    floats: &'a [f32],
}

impl<'a> Cursor<'a> {
    fn words(&mut self, count: usize) -> &'a [u32] {
        let (record, rest) = self.words.split_at(count);
        self.words = rest;
        record
    }

    fn floats<const N: usize>(&mut self) -> [f32; N] {
        let (record, rest) = self.floats.split_at(N);
        self.floats = rest;
        record.try_into().unwrap()
    }

    fn contains(&mut self, point: [f32; 2]) -> bool {
        let inverse: Xform = self.floats();
        let rect = self.floats();
        contains_rect(&rect, geom::xform_point(&inverse, point))
    }

    fn mapping(&mut self) -> OverrideInverse {
        match self.words(1)[0] {
            1 => OverrideInverse::Affine(self.floats()),
            2 => OverrideInverse::Singular,
            _ => OverrideInverse::None,
        }
    }

    fn pick_tree(&mut self, point: [f32; 2]) -> Option<(Id, OverrideInverse)> {
        while let Some((&op, rest)) = self.words.split_first() {
            self.words = rest;
            if op == CLIP {
                let skips = self.words(2);
                if !self.contains(point) {
                    self.words = &self.words[skips[0] as usize..];
                    self.floats = &self.floats[skips[1] as usize..];
                }
            } else {
                let id = self.words(1)[0];
                let contains = self.contains(point);
                let mapping = self.mapping();
                if contains {
                    return Some((id, mapping));
                }
            }
        }
        None
    }

    fn pick_drawn(&mut self, point: [f32; 2]) -> Option<(Id, OverrideInverse)> {
        let mut proxy = None;
        while !self.words.is_empty() {
            let record = self.words(3);
            let id = record[0];
            let ignore = record[1] == u32::from(HIT_IGNORE);
            let scissor_miss = record[2] != 0 && scissor_misses(&self.floats(), point);
            let contains = self.contains(point);
            let mapping = self.mapping();
            let count = self.words(1)[0] as usize;
            let ancestors = self.words(count);
            let nearest = if ignore && count != 0 {
                Some((ancestors[0], self.mapping()))
            } else {
                None
            };
            if scissor_miss || !contains {
                continue;
            }
            if let Some((p, _)) = proxy {
                if id != p && !ancestors.contains(&p) {
                    return proxy;
                }
                // Keep the proxy unless the nearest input ancestor is strictly below it.
                if nearest.is_some() && !ancestors[1..].contains(&p) {
                    continue;
                }
            }
            if !ignore {
                return Some((id, mapping));
            }
            if nearest.is_some() {
                proxy = nearest;
            }
        }
        proxy
    }
}
