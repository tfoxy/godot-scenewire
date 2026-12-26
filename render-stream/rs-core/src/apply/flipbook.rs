use super::{maps, Applier, IdMap, PayloadStore};
use crate::delivery::DeliveryPrefs;
use crate::{
    flipbooks::{Begin, Frame},
    state::{EntryStatus, Hash, Id, Item, ResolvedState, Texture, TextureKind},
};
use std::{collections::BTreeSet, sync::Arc};

#[derive(Clone)]
struct Displayed {
    begin: Arc<Begin>,
    content_version: i64,
    host_us: f64,
    index: usize,
}

impl Displayed {
    fn update(&mut self, host_us: f64) -> bool {
        self.host_us = self.host_us.max(host_us);
        let elapsed = (self.host_us - self.begin.begin_us as f64).max(0.0);
        let frame = (elapsed * self.begin.fps / 1_000_000.).floor();
        let len = self.begin.frames.len();
        let index = if self.begin.looping {
            (frame % len as f64) as usize
        } else {
            (frame as usize).min(len - 1)
        };
        std::mem::replace(&mut self.index, index) != index
    }

    fn same_selection(&self, other: &Self) -> bool {
        Arc::ptr_eq(&self.begin, &other.begin) && self.index == other.index
    }

    fn animating(&self) -> bool {
        let len = self.begin.frames.len();
        len > 1 && (self.begin.looping || self.index < len - 1)
    }
}

#[derive(Default)]
pub(super) struct Flipbooks {
    displayed: IdMap<Displayed>,
    anchor: (f64, f64),
    /// Resolved texture entries named by the newest accepted set, for ordinary residency.
    pub(super) textures: BTreeSet<Id>,
    pub(super) textures_dirty: bool,
    pub(super) deferred: BTreeSet<Hash>,
    pub(super) dirty: Vec<Id>,
}

impl Flipbooks {
    pub(super) fn selected(&self, item: &Item) -> Option<(usize, &Frame)> {
        let book = self.displayed.get(&item.id)?;
        (book.content_version == item.content_version)
            .then(|| (book.begin.command, &book.begin.frames[book.index]))
    }

    pub(super) fn selected_payloads<'a>(
        &'a self,
        state: &'a ResolvedState,
        delivery: &'a DeliveryPrefs,
    ) -> impl Iterator<Item = (Id, Hash)> + 'a {
        self.displayed.iter().flat_map(move |(&id, book)| {
            let frame = &book.begin.frames[book.index];
            [Some(frame.texture), frame_map(state, frame.texture)]
                .into_iter()
                .flatten()
                .filter_map(move |texture| {
                    Some((id, delivery.select(frame_source(state, texture)?)?.hash))
                })
        })
    }

    fn picture<'a>(
        &mut self,
        state: &ResolvedState,
        host_us: i64,
        local_us: f64,
        begins: impl Iterator<Item = &'a Arc<Begin>>,
    ) {
        self.anchor = (host_us as f64, local_us);
        let mut next = IdMap::default();
        for begin in begins {
            let Some(item) = state.items.get(&begin.item) else {
                continue;
            };
            let old = self.displayed.remove(&begin.item);
            let mut book = old
                .as_ref()
                .filter(|d| Arc::ptr_eq(&d.begin, begin))
                .cloned()
                .unwrap_or_else(|| Displayed {
                    begin: Arc::clone(begin),
                    content_version: item.content_version,
                    host_us: begin.begin_us as f64,
                    index: 0,
                });
            book.update(self.anchor.0);
            if !old.as_ref().is_some_and(|d| d.same_selection(&book)) {
                self.dirty.push(begin.item);
            }
            next.insert(begin.item, book);
        }
        self.dirty.extend(self.displayed.keys().copied());
        self.displayed = next;
    }

    fn sample(&mut self, local_us: f64) {
        let host_us = self.anchor.0 + (local_us - self.anchor.1).max(0.0);
        for (&id, book) in &mut self.displayed {
            if book.animating() && book.update(host_us) {
                self.dirty.push(id);
            }
        }
    }
}

impl Applier {
    /// Prepare the frame-table references with the accepted transaction. The separately
    /// reported payloads may be fetched in the background without holding the transaction.
    pub fn prepare_flipbooks<'a>(
        &mut self,
        state: &ResolvedState,
        begins: impl Iterator<Item = &'a Arc<Begin>>,
    ) {
        if let Some(books) = &mut self.flipbooks {
            books.textures.clear();
        }
        // Asked only once a frame has a specular map, which needs the grant.
        let mut reads = None;
        for frame in begins.flat_map(|begin| &begin.frames) {
            let books = self.flipbooks.get_or_insert_with(Default::default);
            books.textures_dirty = true;
            books.textures.insert(frame.texture);
            if let Some(source) = frame_source(state, frame.texture) {
                books.textures.insert(source.id);
            }
            // The map is fetched like the image, where a program may read it.
            let map = frame_map(state, frame.texture).filter(|_| {
                *reads.get_or_insert_with(|| {
                    self.names.reads_maps(state, |hash| {
                        maps::may_read(&self.programs, &self.global_programs, hash)
                    })
                })
            });
            if let Some(map) = map {
                books.textures.insert(map);
                // A proxy map's target.
                books
                    .textures
                    .extend(frame_source(state, map).map(|source| source.id));
            }
        }
    }

    pub fn append_flipbook_payloads(
        &self,
        state: &ResolvedState,
        store: &PayloadStore,
        out: &mut Vec<Hash>,
    ) {
        let Some(books) = &self.flipbooks else {
            return;
        };
        for id in &books.textures {
            let Some(selection) = state.textures.get(id).and_then(|t| self.delivery.select(t))
            else {
                continue;
            };
            if store.has_pixels(&selection.hash) || out.contains(&selection.hash) {
                continue;
            }
            if self.resident.get(id).is_some_and(|r| {
                r.hash == Some(selection.hash)
                    || super::kept_hash(&self.delivery, r, &state.textures[id]).is_some()
            }) {
                continue;
            }
            out.push(selection.hash);
        }
    }

    pub fn inherit_flipbooks(&mut self, old: &mut Self) {
        self.flipbooks = old.flipbooks.take();
    }

    pub fn reset_flipbooks_for_resync(&mut self) {
        self.flipbooks = None;
    }

    pub fn flipbooks_visible(&self) -> bool {
        self.flipbooks
            .as_ref()
            .is_some_and(|b| !b.displayed.is_empty())
    }

    pub fn flipbooks_animating(&self) -> bool {
        self.flipbooks
            .as_ref()
            .is_some_and(|b| b.displayed.values().any(Displayed::animating))
    }

    /// Anchor only a picture about to draw. Accepted host state can be ahead of it.
    pub fn flipbook_picture<'a>(
        &mut self,
        state: &ResolvedState,
        host_us: i64,
        local_us: f64,
        begins: impl Iterator<Item = &'a Arc<Begin>>,
    ) -> bool {
        if self.prepared || self.first {
            return false;
        }
        let mut begins = begins.peekable();
        if begins.peek().is_none() && self.flipbooks.is_none() {
            return false;
        }
        let books = self.flipbooks.get_or_insert_with(Default::default);
        books.picture(state, host_us, local_us, begins);
        !books.dirty.is_empty()
    }

    /// Extrapolate the last drawn anchor only when there is no pending picture.
    pub fn sample_flipbooks(&mut self, local_us: f64) -> bool {
        if self.prepared || self.first {
            return false;
        }
        let Some(books) = &mut self.flipbooks else {
            return false;
        };
        books.sample(local_us);
        !books.dirty.is_empty()
    }

    pub(super) fn inherit_flipbook_display(&mut self, root: &Self) {
        if self.flipbooks.is_none() && root.flipbooks.is_none() {
            return;
        }
        let books = self.flipbooks.get_or_insert_with(Default::default);
        let mut changed = Vec::new();
        for (&id, old) in &books.displayed {
            if !root
                .flipbooks
                .as_ref()
                .and_then(|b| b.displayed.get(&id))
                .is_some_and(|new| old.same_selection(new))
            {
                changed.push(id);
            }
        }
        let mut next = IdMap::default();
        if let Some(root) = &root.flipbooks {
            for (&id, new) in &root.displayed {
                if !books.displayed.contains_key(&id) {
                    changed.push(id);
                }
                next.insert(id, new.clone());
            }
        }
        books.displayed = next;
        books.dirty.extend(changed);
    }
}

/// Resolve the texture sampled by the lowering, following an optional diffuse and one proxy.
fn frame_source(state: &ResolvedState, id: Id) -> Option<&Texture> {
    let texture = state
        .textures
        .get(&id)
        .filter(|t| t.status == EntryStatus::Ok)?;
    let diffuse = texture
        .canvas
        .as_ref()
        .and_then(|c| c.diffuse)
        .unwrap_or(id);
    state
        .textures
        .get(&super::proxy_hop(state, diffuse))
        .filter(|t| t.status == EntryStatus::Ok)
}

/// The specular map a draw of frame texture `id` reads, when it has one that can draw.
pub(super) fn frame_map(state: &ResolvedState, id: Id) -> Option<Id> {
    let texture = state
        .textures
        .get(&id)
        .filter(|t| t.status == EntryStatus::Ok)?;
    let map = texture.canvas.as_ref()?.maps?.specular?;
    frame_source(state, map).map(|_| map)
}

// Loading previews do not create a resident frame texture.
pub(super) fn frame_resident(
    state: &ResolvedState,
    resident: &super::IdMap<super::residency::Resident>,
    id: Id,
) -> bool {
    let Some(source) = frame_source(state, id) else {
        return false;
    };
    resident.get(&source.id).is_some_and(|r| {
        r.kind == source.kind
            && (source.kind != TextureKind::Viewport
                || source
                    .viewport
                    .is_some_and(|v| state.viewports.contains_key(&v)))
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::apply::{
        lower::TexRef,
        override_tests::{applier, full_delta_tex, tex_scene, C1},
    };
    use crate::flipbooks::{Event, Record, Validation};
    use crate::state::{Command, TxDelta};

    fn begin(id: i64, looping: bool) -> Arc<Begin> {
        Arc::new(Begin {
            id,
            item: C1,
            command: 0,
            begin_us: 1000,
            fps: 10.,
            looping,
            frames: vec![
                Frame {
                    texture: 5,
                    source: [0., 0., 8., 8.],
                    destination: [0., 0., 30., 20.],
                },
                Frame {
                    texture: 6,
                    source: [2., 1., 4., 4.],
                    destination: [7., 11., 17., 13.],
                },
            ],
        })
    }

    fn selection(a: &Applier) -> TexRef {
        a.items[&C1].lowered.draws[0].tex
    }

    #[test]
    fn flipbook_boundaries_loop_hold_and_reanchor() {
        let (state, store, _) = tex_scene();
        let mut a = applier();
        let looping = begin(1, true);
        let held = begin(2, false);
        assert!(!a.sample_flipbooks(0.));
        a.apply(&state, &full_delta_tex(&state), &store);
        assert!(!a.flipbook_picture(&state, 1000, 100., std::iter::empty()));
        assert!(!a.sample_flipbooks(100_100.));
        assert!(!a.flipbooks_animating());

        assert!(a.flipbook_picture(&state, 1000, 100., std::iter::once(&looping)));
        assert!(a.reapply(&state, &store));
        assert!(!a.sample_flipbooks(100_099.));
        assert!(a.sample_flipbooks(100_100.));
        assert_eq!(a.flipbooks.as_ref().unwrap().displayed[&C1].index, 1);
        assert!(a.reapply(&state, &store));
        assert!(!a.sample_flipbooks(100_101.));

        assert!(!a.flipbook_picture(&state, 21_000, 200_000., std::iter::once(&looping)));
        assert!(!a.sample_flipbooks(379_999.));
        assert!(a.sample_flipbooks(380_000.));
        assert_eq!(a.flipbooks.as_ref().unwrap().displayed[&C1].index, 0);

        assert!(a.flipbook_picture(&state, 101_000, 400_000., std::iter::once(&held)));
        assert!(a.reapply(&state, &store));
        assert!(a.flipbooks_visible());
        assert!(!a.flipbooks_animating());
        assert!(!a.sample_flipbooks(9_000_000.));
        assert_eq!(a.flipbooks.as_ref().unwrap().displayed[&C1].index, 1);
    }

    #[test]
    fn flipbook_falls_back_until_an_otherwise_unused_frame_texture_arrives() {
        let (mut state, mut store, host_hash) = tex_scene();
        let frame_hash = Hash([8; 32]);
        let mut frame = state.textures[&5].clone();
        frame.id = 6;
        frame.hash = Some(frame_hash);
        frame.size_override = Some([16, 16]);
        state.textures.insert(frame.id, frame);
        // A negative source width carries a flip independently of the destination.
        let items = state.items.get_mut(&C1).unwrap();
        let Command::TextureRectRegion { src, .. } = &mut items.commands.list[0] else {
            panic!("expected fixture to draw a texture region");
        };
        src[2] = -30.;
        let begin = begin(1, true);
        let delta = full_delta_tex(&state);
        let mut a = applier();
        a.prepare(&state, &delta);
        a.prepare_flipbooks(&state, std::iter::once(&begin));
        let mut required = Vec::new();
        a.needed(&state, &delta, &store, &mut required);
        assert!(required.is_empty());
        a.append_flipbook_payloads(&state, &store, &mut required);
        assert_eq!(required, [frame_hash]);
        a.defer_flipbook(frame_hash);
        a.apply(&state, &delta, &store);
        let original = a.items[&C1].lowered.verts.clone();
        assert!(a.flipbook_picture(&state, 101_000, 500., std::iter::once(&begin)));
        assert!(a.reapply(&state, &store));
        assert_eq!(selection(&a), TexRef::Wire(5));
        assert_eq!(a.items[&C1].lowered.verts, original);
        let pixels = store.textures[&host_hash].clone();
        store.textures.insert(frame_hash, pixels);
        assert!(a.revisit(&state, &store));
        assert_eq!(selection(&a), TexRef::Wire(6));
        let animated = &a.items[&C1].lowered.verts;
        for (drawn, host) in animated.iter().zip(original) {
            assert_eq!(drawn.color, host.color);
        }
        assert_eq!(animated[0].pos, [24., 11.]);
        assert_eq!(animated[2].pos, [7., 24.]);
        assert_eq!(animated[0].uv, [2. / 16., 1. / 16.]);
        assert!(matches!(
            state.items[&C1].commands.list[0],
            Command::TextureRectRegion {
                tex: Some(5),
                src: [0., 0., -30., 20.],
                ..
            }
        ));
    }

    #[test]
    fn flipbook_payload_arrival_redraws_only_a_selected_or_captured_texture() {
        for captured in [false, true] {
            let (mut state, mut store, host_hash) = tex_scene();
            let frame_hash = Hash([8; 32]);
            let mut frame = state.textures[&5].clone();
            frame.id = 6;
            frame.hash = Some(frame_hash);
            state.textures.insert(frame.id, frame);
            if captured {
                let mut item = state.items[&C1].clone();
                item.id = C1 + 1;
                let Command::TextureRectRegion { tex, .. } = &mut item.commands.list[0] else {
                    panic!("expected fixture to draw a texture region");
                };
                *tex = Some(6);
                state.items.insert(item.id, item);
            }
            let delta = full_delta_tex(&state);
            let begin = begin(1, true);
            let mut a = applier();
            a.prepare(&state, &delta);
            a.prepare_flipbooks(&state, std::iter::once(&begin));
            a.defer_flipbook(frame_hash);
            if captured {
                a.defer(frame_hash);
            }
            a.apply(&state, &delta, &store);
            assert!(a.flipbook_picture(&state, 1000, 0., std::iter::once(&begin)));
            assert!(a.reapply(&state, &store));
            assert_eq!(selection(&a), TexRef::Wire(5));

            let pixels = store.textures[&host_hash].clone();
            store.textures.insert(frame_hash, pixels);
            assert_eq!(a.revisit(&state, &store), captured);
            if captured {
                assert!(a.resident.contains_key(&6));
            } else {
                assert!(!a.revisit(&state, &store));
                assert!(a.sample_flipbooks(100_000.));
                assert!(a.reapply(&state, &store));
                assert_eq!(selection(&a), TexRef::Wire(6));
            }
        }
    }

    #[test]
    fn flipbook_content_replacement_cancel_and_remove() {
        let (mut state, store, _) = tex_scene();
        let mut frame = state.textures[&5].clone();
        frame.id = 6;
        state.textures.insert(frame.id, frame);
        let mut a = applier();
        let mut registry = Validation::new();
        let announce = |event| {
            Some(Box::new(Record {
                seq: 1,
                frame: 1,
                time: 101_000,
                events: vec![event],
            }))
        };
        registry.pending = announce(Event::Begin(begin(1, true)));
        registry.transaction(&state, false).unwrap();
        let full = full_delta_tex(&state);
        a.prepare_flipbooks(&state, registry.begins());
        a.apply(&state, &full, &store);
        assert!(a.flipbook_picture(&state, 101_000, 0., registry.begins()));
        assert!(a.reapply(&state, &store));
        assert_eq!(selection(&a), TexRef::Wire(6));

        let upsert = TxDelta {
            items_upserted: vec![C1],
            ..TxDelta::default()
        };
        state.items.get_mut(&C1).unwrap().content_version += 1;
        registry.transaction(&state, false).unwrap();
        a.apply(&state, &upsert, &store);
        assert!(a.flipbook_picture(&state, 102_000, 1_000., registry.begins()));
        assert!(a.reapply(&state, &store));
        assert!(!a.flipbooks_visible());
        assert_eq!(selection(&a), TexRef::Wire(5));

        state.items.get_mut(&C1).unwrap().content_version += 1;
        registry.pending = announce(Event::Begin(begin(2, true)));
        registry.transaction(&state, false).unwrap();
        a.prepare_flipbooks(&state, registry.begins());
        a.apply(&state, &upsert, &store);
        assert!(a.flipbook_picture(&state, 103_000, 2_000., registry.begins()));
        assert!(a.reapply(&state, &store));
        assert_eq!(selection(&a), TexRef::Wire(6));

        registry.pending = announce(Event::Begin(begin(3, false)));
        registry.transaction(&state, false).unwrap();
        // A cancel for the superseded ID folds before the next picture and leaves the new owner.
        registry.pending = announce(Event::Cancel(2));
        registry.transaction(&state, false).unwrap();
        assert!(a.flipbook_picture(&state, 104_000, 3_000., registry.begins()));
        assert!(a.reapply(&state, &store));
        assert!(a.flipbooks_visible() && !a.flipbooks_animating());

        registry.pending = announce(Event::Cancel(3));
        registry.transaction(&state, false).unwrap();
        assert!(a.flipbook_picture(&state, 105_000, 4_000., registry.begins()));
        assert!(a.reapply(&state, &store));
        assert_eq!(selection(&a), TexRef::Wire(5));

        registry.pending = announce(Event::Begin(begin(4, true)));
        registry.transaction(&state, false).unwrap();
        assert!(a.flipbook_picture(&state, 106_000, 5_000., registry.begins()));
        assert!(a.reapply(&state, &store));
        state.items.remove(&C1);
        registry.transaction(&state, false).unwrap();
        a.apply(
            &state,
            &TxDelta {
                items_removed: vec![C1],
                ..TxDelta::default()
            },
            &store,
        );
        assert!(a.flipbook_picture(&state, 107_000, 6_000., registry.begins()));
        assert!(a.reapply(&state, &store));
        assert!(!a.items.contains_key(&C1) && !a.flipbooks_visible());
    }

    #[test]
    fn flipbook_uses_frame_destination_and_keeps_tiling_transpose_and_modulate() {
        let (mut state, store, hash) = tex_scene();
        let mut second = state.textures[&5].clone();
        second.id = 6;
        second.hash = Some(hash);
        state.textures.insert(second.id, second);
        state.items.get_mut(&C1).unwrap().commands.list[0] = Command::TextureRect {
            tex: Some(5),
            tile: true,
            transpose: true,
            rect: [3., 6., -30., 20.],
            modulate: [0.3, 0.5, 0.7, 0.8],
        };
        let mut a = applier();
        let begin = begin(1, true);
        a.prepare_flipbooks(&state, std::iter::once(&begin));
        a.apply(&state, &full_delta_tex(&state), &store);
        let host = a.items[&C1].lowered.clone();
        assert!(a.flipbook_picture(&state, 101_000, 0., std::iter::once(&begin)));
        assert!(a.reapply(&state, &store));
        let drawn = &a.items[&C1].lowered;
        assert_eq!(drawn.draws[0].tex, TexRef::Wire(6));
        assert!(drawn.draws[0].force_repeat);
        for (drawn, host) in drawn.verts.iter().zip(host.verts) {
            assert_eq!(drawn.color, host.color);
        }
        assert_eq!(drawn.verts[0].pos, [20., 11.]);
        assert_eq!(drawn.verts[2].pos, [7., 28.]);
        let uv: Vec<_> = drawn.verts.iter().map(|v| v.uv).collect();
        assert!(uv.contains(&[0.25, 0.125]));
        assert!(uv.contains(&[0.75, 0.625]));
    }
}
