//! `canvas2d`: each transaction's root view replaces the root's cull mask and clear colour, after
//! the start, a resize and a lost context alike.
use super::override_tests::{applier, base, full_delta, C2, G, P};
use super::static_cache::StaticState;
use super::*;
use crate::state::*;

const ALL: u32 = 0xffff_ffff;
const BLACK: [f32; 4] = [0.0, 0.0, 0.0, 1.0];
const RED: [f32; 4] = [1.0, 0.0, 0.0, 1.0];
const BLUE: [f32; 4] = [0.0, 0.0, 1.0, 1.0];

fn view(mask: u32, clear: [f32; 4]) -> Option<RootView> {
    Some(RootView {
        canvas_cull_mask: mask,
        snap_2d: [false; 2],
        clear_color: clear,
    })
}

/// `base()` with only the children of P drawing, C2 on the second layer.
fn scene() -> ResolvedState {
    let mut s = base();
    s.items.get_mut(&G).unwrap().commands.list.clear();
    s.items.get_mut(&C2).unwrap().visibility_layer = 2;
    s.root_view = view(ALL, BLACK);
    s
}

/// An applier that holds `s` with P's subtree in a baked layer.
fn cached(s: &ResolvedState) -> Applier {
    let mut a = applier();
    let row = [
        1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
    ];
    a.set_overrides(&[P], &row).unwrap();
    a.apply(s, &full_delta(s), &PayloadStore::default());
    assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
    a
}

fn consume(a: &mut Applier) {
    a.list.consumed();
    if let Some(set) = a.surfaces.as_mut() {
        set.consumed();
    }
}

/// A transaction that changes the root view and nothing else.
fn root_view_tx(a: &mut Applier, s: &mut ResolvedState, view: Option<RootView>) {
    consume(a);
    s.seq += 1;
    s.root_view = view;
    let delta = TxDelta {
        seq: s.seq,
        ..TxDelta::default()
    };
    a.apply(s, &delta, &PayloadStore::default());
}

/// A resize as the browser core makes it: its viewport still has the session's mask and clear.
/// The scene's subtree is at y 200 to 235, so the new size still shows it.
fn resize(a: &mut Applier, s: &ResolvedState) {
    consume(a);
    let start = *applier().viewport();
    a.set_viewport(Viewport {
        width: 320,
        height: 300,
        ..start
    });
    assert!(a.reapply(s, &PayloadStore::default()));
}

/// The indices P's baked layer draws: six per rect.
fn baked(a: &Applier) -> usize {
    let set = a.surfaces.as_ref().expect("a baked layer");
    set.passes().next().unwrap().0.indices.len()
}

#[test]
fn a_mask_change_hides_and_shows_items_in_a_cached_layer() {
    for resized in [false, true] {
        let mut s = scene();
        let mut a = cached(&s);
        assert_eq!(baked(&a), 12);
        if resized {
            resize(&mut a, &s);
        }
        root_view_tx(&mut a, &mut s, view(1, BLACK));
        assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
        assert_eq!(baked(&a), 6, "resized {resized}");
        root_view_tx(&mut a, &mut s, view(ALL, BLACK));
        assert_eq!(baked(&a), 12, "resized {resized}");
    }
}

#[test]
fn a_clear_colour_change_alone_redraws_with_it() {
    let mut s = scene();
    let mut a = cached(&s);
    root_view_tx(&mut a, &mut s, view(ALL, RED));
    assert_eq!(a.list.target.clear, RED);
    assert!(a.list.dirty.all);
    // The same view again changes nothing: no full redraw and no new bake.
    let bakes = a.static_cache.stats(P).unwrap().bakes;
    root_view_tx(&mut a, &mut s, view(ALL, RED));
    assert!(!a.list.dirty.all);
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, bakes);
}

#[test]
fn a_resize_keeps_the_streams_root_view() {
    let mut s = scene();
    let mut a = cached(&s);
    root_view_tx(&mut a, &mut s, view(1, RED));
    resize(&mut a, &s);
    assert_eq!(a.viewport().width, 320);
    assert_eq!((a.viewport().cull_mask, a.viewport().clear), (1, RED));
    assert_eq!(a.list.target.clear, RED);
    assert_eq!(baked(&a), 6);
    // And it still follows the stream after the resize.
    root_view_tx(&mut a, &mut s, view(ALL, BLUE));
    assert_eq!(a.list.target.clear, BLUE);
    assert_eq!(baked(&a), 12);
}

#[test]
fn a_surface_that_inherits_the_clear_colour_follows_the_root_view() {
    let mut s = super::surface_tests::scene();
    s.viewports.get_mut(&5).unwrap().transparent = false;
    s.root_view = view(ALL, RED);
    // `full_delta` upserts one canvas; this scene has two, and a texture.
    let delta = TxDelta {
        canvases_upserted: s.canvases.keys().copied().collect(),
        textures_upserted: s.textures.keys().copied().collect(),
        ..full_delta(&s)
    };
    let mut a = applier();
    a.apply(&s, &delta, &PayloadStore::default());
    let clear = |a: &Applier| {
        let set = a.surfaces.as_ref().unwrap();
        set.applier(5).unwrap().list.target.clear
    };
    assert_eq!(clear(&a), RED);
    // The surface keeps its own mask.
    root_view_tx(&mut a, &mut s, view(1, BLUE));
    assert_eq!(clear(&a), BLUE);
    let pass = a.surfaces.as_ref().unwrap().applier(5).unwrap();
    assert_eq!(pass.viewport().cull_mask, ALL);
    assert!(pass.list.dirty.draws);
}
