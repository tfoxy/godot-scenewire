//! the override table in the applier. The oracle is
//! the game making the same change: a base state plus an override paints exactly what the
//! variant state paints (`paint_digest`), through the walk, the rows-only path and the redraw
//! path; each sabotage must be caught.

use super::overrides::{OverrideSabotage, Refresh, HIT_IGNORE, HIT_INPUT, OVERRIDE_FLOATS};
use super::*;
use crate::state::*;

pub(super) const CANVAS: Id = 1;
/// G (top) > P (overridden) > C1, C2; Q a sibling of G.
pub(super) const G: Id = 10;
pub(super) const P: Id = 11;
pub(super) const C1: Id = 12;
pub(super) const C2: Id = 13;
pub(super) const Q: Id = 14;

#[test]
fn static_cache_registration_distinguishes_cached_from_frozen() {
    let mut a = applier();
    let mut vals = [0.0; OVERRIDE_FLOATS];
    vals[0] = 1.0;
    vals[3] = 1.0;
    vals[6..11].fill(1.0);
    vals[11] = 1.0;
    a.set_overrides(&[P as u32], &vals).unwrap();
    let frozen = *a.overrides().next().unwrap().1;
    vals[11] = 2.0;
    a.set_overrides(&[P as u32], &vals).unwrap();
    let cached = *a.overrides().next().unwrap().1;
    assert!(frozen.frozen && cached.frozen);
    assert_ne!(cached, frozen, "cached registration must survive decoding");
}

#[test]
fn static_cache_override_modes_register_and_release_atomically() {
    let mut a = applier();
    let mut vals = [0.0; OVERRIDE_FLOATS];
    vals[0] = 1.0;
    vals[3] = 1.0;
    vals[6..11].fill(1.0);
    for mode in [0.0, 1.0, 2.0, -3.0, 3.0, 2.0] {
        vals[11] = mode;
        a.set_overrides(&[P as u32], &vals).unwrap();
        let o = *a.overrides().next().unwrap().1;
        assert_eq!(o.frozen, mode != 0.0);
        assert_eq!(o.cached, mode == 2.0);
        assert_eq!(a.static_cache.stats(P).is_some(), mode == 2.0);
    }
    for (mode, frozen, cached) in [(4.0, false, false), (5.0, true, false), (6.0, true, true)] {
        vals[11] = mode;
        a.set_overrides(&[P as u32], &vals).unwrap();
        let o = *a.overrides().next().unwrap().1;
        assert_eq!(o.frozen, frozen);
        assert_eq!(o.cached, cached);
        assert_eq!(a.static_cache.stats(P).is_some(), cached);
    }
    let totals = *a.static_cache.totals();
    a.set_overrides(&[P as u32], &vals).unwrap();
    assert_eq!(*a.static_cache.totals(), totals);
    let mut invalid = vals;
    invalid[0] = f32::NAN;
    assert!(a.set_overrides(&[Q as u32], &invalid).is_err());
    assert!(a.set_overrides(&[Q as u32, Q as u32], &[vals, vals].concat()).is_err());
    assert_eq!(*a.static_cache.totals(), totals);
    assert!(a.static_cache.stats(P).is_some());
    assert!(a.static_cache.stats(Q).is_none());
    a.set_overrides(&[], &[]).unwrap();
    assert!(a.static_cache.is_empty());
    assert_eq!(a.static_cache.totals().releases, totals.releases + 1);
}

#[test]
fn static_cache_pending_registration_stays_live_and_survives_rebuild() {
    let state = base();
    let mut a = applier();
    let mut vals = [0.0; OVERRIDE_FLOATS];
    vals[0] = 1.0;
    vals[3] = 1.0;
    vals[6..11].fill(1.0);
    vals[11] = 2.0;
    a.set_overrides(&[P as u32], &vals).unwrap();
    a.sync_frozen(&state);
    // A request remains live until eligibility and a successful bake establish the hold.
    assert!(a.frozen.is_empty());
    assert!(a.frozen_display.is_empty());
    let mut replacement = applier();
    replacement.inherit_overrides(&mut a);
    assert!(a.static_cache.is_empty());
    assert!(replacement.static_cache.stats(P).is_some());
    assert!(replacement.overrides().next().unwrap().1.cached);
    replacement.set_overrides(&[], &[]).unwrap();
    replacement.sync_frozen(&state);
    assert!(replacement.static_cache.is_empty());
    assert!(replacement.frozen.is_empty());
    assert!(replacement.frozen_display.is_empty());
    assert!(replacement.reconcile_frozen);
}

pub(super) fn item(id: Id, parent: Parent, children: Vec<Id>, rect: Option<[f32; 4]>) -> Item {
    Item {
        id,
        origin: Origin::Created,
        parent: Some(parent),
        children,
        visible: true,
        draw_index: id as i64,
        z_index: 0,
        z_relative: true,
        behind: false,
        clip: false,
        custom_rect: false,
        visibility_layer: 1,
        texture_filter: Filter::Default,
        texture_repeat: Repeat::Default,
        material: None,
        use_parent_material: false,
        instance_params: Vec::new(),
        canvas_group: None,
        copy_to_backbuffer: None,
        use_identity_transform: false,
        skeleton: None,
        light_mask: 1,
        content_version: 1,
        xform: geom::IDENTITY,
        modulate: [1.0; 4],
        self_modulate: [1.0; 4],
        custom_rect_rect: [0.0; 4],
        commands: Commands {
            list: rect
                .map(|r| {
                    vec![Command::Rect {
                        aa: false,
                        rect: r,
                        color: [0.5, 0.25, 1.0, 1.0],
                    }]
                })
                .unwrap_or_default(),
            ..Commands::default()
        },
    }
}

pub(super) fn in_item(id: Id) -> Parent {
    Parent {
        kind: ParentKind::Item,
        id,
    }
}

/// The base scene: G at (10, 200), P at (5, 0) under it, its children drawing, Q beside G.
pub(super) fn base() -> ResolvedState {
    let mut s = ResolvedState::empty(13);
    let canvas_parent = Parent {
        kind: ParentKind::Canvas,
        id: CANVAS,
    };
    let mut g = item(G, canvas_parent, vec![P], Some([0.0, 0.0, 4.0, 4.0]));
    g.xform = [1.0, 0.0, 0.0, 1.0, 10.0, 200.0];
    let mut p = item(P, in_item(G), vec![C1, C2], None);
    p.xform = [1.0, 0.0, 0.0, 1.0, 5.0, 0.0];
    let mut c1 = item(C1, in_item(P), vec![], Some([0.0, 0.0, 30.0, 20.0]));
    c1.xform = [1.0, 0.0, 0.0, 1.0, 2.0, 3.0];
    let c2 = item(C2, in_item(P), vec![], Some([10.0, 25.0, 20.0, 10.0]));
    let q = item(Q, canvas_parent, vec![], Some([300.0, 10.0, 20.0, 20.0]));
    for it in [g, p, c1, c2, q] {
        s.items.insert(it.id, it);
    }
    s.canvases.insert(
        CANVAS,
        Canvas {
            id: CANVAS,
            origin: Origin::RootQuery,
            root: true,
            attached: true,
            layer: 0,
            sublayer: 0,
            items: vec![G, Q],
            xform: geom::IDENTITY,
            modulate: [1.0; 4],
        },
    );
    s
}

pub(super) fn full_delta(s: &ResolvedState) -> TxDelta {
    TxDelta {
        full: true,
        canvases_upserted: vec![CANVAS],
        items_upserted: s.items.keys().copied().collect(),
        items_commands: s.items.keys().copied().collect(),
        ..TxDelta::default()
    }
}

pub(super) fn applier() -> Applier {
    Applier::new(Viewport {
        width: 640,
        height: 360,
        clear: [0.0, 0.0, 0.0, 1.0],
        global_xform: geom::IDENTITY,
        cull_mask: 0xffff_ffff,
        format: Format::Rgb10A2,
    })
}

/// A packed table of one override (frozen false).
fn table(id: Id, xf: Xform, modulate: [f32; 4], visible: bool) -> (Vec<u32>, Vec<f32>) {
    let mut v = Vec::with_capacity(OVERRIDE_FLOATS);
    v.extend_from_slice(&xf);
    v.extend_from_slice(&modulate);
    v.push(if visible { 1.0 } else { 0.0 });
    v.push(0.0); // frozen
    v.extend_from_slice(&[0.0; 4]); // clip outsets
    (vec![id], v)
}

#[test]
fn raise_orders_a_subtree_within_its_canvas_and_keeps_its_clip() {
    let mut s = base();
    let g = s.items.get_mut(&G).unwrap();
    g.clip = true;
    g.custom_rect = true;
    g.custom_rect_rect = [0., 0., 30., 60.];
    let c1 = s.items.get_mut(&C1).unwrap();
    c1.z_index = Z_MAX;
    let c2 = s.items.get_mut(&C2).unwrap();
    c2.z_relative = false;
    c2.z_index = Z_MIN;
    let q = s.items.get_mut(&Q).unwrap();
    q.z_index = Z_MAX;
    q.xform = [1., 0., 0., 1., -280., 195.];

    const OTHER_CANVAS: Id = 2;
    const OTHER_ITEM: Id = 20;
    let mut canvas = s.canvases[&CANVAS].clone();
    canvas.id = OTHER_CANVAS;
    canvas.layer = 1;
    canvas.items = vec![OTHER_ITEM];
    s.canvases.insert(OTHER_CANVAS, canvas);
    s.items.insert(
        OTHER_ITEM,
        item(
            OTHER_ITEM,
            Parent { kind: ParentKind::Canvas, id: OTHER_CANVAS },
            vec![],
            Some([0., 0., 4., 4.]),
        ),
    );

    let mut a = applier();
    let store = PayloadStore::default();
    a.apply(&s, &full_delta(&s), &store);
    let order = |a: &Applier| a.attach.iter().map(|e| e.item).collect::<Vec<_>>();
    let original = [C2, G, C1, Q, OTHER_ITEM];
    assert_eq!(order(&a), original);
    assert_eq!(a.hit_test(22., 207.), Some(Q));

    let (ids, mut vals) = table(P, geom::IDENTITY, WHITE, true);
    vals[11] = 4.;
    a.set_overrides(&ids, &vals).unwrap();
    assert_eq!(a.refresh_overrides(&s, &store), Refresh::Walked);
    assert_eq!(order(&a), [G, Q, C2, C1, OTHER_ITEM]);
    assert_eq!(a.hit_test(22., 207.), Some(C1));
    assert_eq!(a.hit_test(42., 207.), None);
    a.set_hit_filters(&[C1, Q], &[HIT_INPUT, HIT_INPUT]).unwrap();
    assert_eq!(a.pick(&s, 22., 207.), Some(C1));

    vals[11] = 0.;
    a.set_overrides(&ids, &vals).unwrap();
    assert_eq!(a.refresh_overrides(&s, &store), Refresh::Walked);
    assert_eq!(order(&a), original);

    vals[11] = 4.;
    a.set_overrides(&ids, &vals).unwrap();
    assert_eq!(a.refresh_overrides(&s, &store), Refresh::Walked);
    a.set_overrides(&[], &[]).unwrap();
    assert_eq!(a.refresh_overrides(&s, &store), Refresh::Walked);
    assert_eq!(order(&a), original);

    let (other_ids, mut other_vals) = table(OTHER_ITEM, geom::IDENTITY, WHITE, true);
    other_vals[11] = 4.;
    a.set_overrides(&other_ids, &other_vals).unwrap();
    assert_eq!(a.refresh_overrides(&s, &store), Refresh::Walked);
    assert_eq!(order(&a), original);
    assert_eq!(a.hit_test(22., 207.), Some(Q));
}

#[test]
fn raise_keeps_canvas_group_ranges_in_one_draw_order_band() {
    let mut s = base();
    s.items.get_mut(&P).unwrap().canvas_group = Some(CanvasGroup {
        mode: CanvasGroupMode::Transparent,
        clear_margin: 0.0,
        fit_empty: true,
        fit_margin: 0.0,
        blur_mipmaps: false,
    });
    let mut a = applier();
    let store = PayloadStore::default();
    a.apply(&s, &full_delta(&s), &store);

    for (root, start, order) in [
        (P, C1, [G, Q, C1, C2, P]),
        (C1, C2, [G, C2, P, Q, C1]),
    ] {
        let (ids, mut vals) = table(root, geom::IDENTITY, WHITE, true);
        vals[11] = 4.;
        a.set_overrides(&ids, &vals).unwrap();
        assert_eq!(a.refresh_overrides(&s, &store), Refresh::Walked);
        assert_eq!(a.attach.iter().map(|e| e.item).collect::<Vec<_>>(), order);
        assert_eq!(
            a.attach.iter().find(|e| e.group_start == Some(P)).unwrap().item,
            start
        );
    }
}

#[test]
fn raise_updates_a_cached_prefix_when_an_ancestor_or_member_changes_band() {
    let mut s = base();
    s.items.get_mut(&G).unwrap().commands.list.clear();
    let store = PayloadStore::default();
    for (root, order) in [(G, [Q, C1, C2]), (C1, [C2, Q, C1])] {
        let mut a = applier();
        let (ids, mut vals) = table(P, geom::IDENTITY, WHITE, true);
        vals[11] = 2.;
        a.set_overrides(&ids, &vals).unwrap();
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(
            a.static_cache.stats(P).unwrap().state,
            super::static_cache::StaticState::Baked
        );

        let (raised_ids, mut raised_vals) = table(root, geom::IDENTITY, WHITE, true);
        raised_vals[11] = 4.;
        a.set_overrides(&[ids, raised_ids].concat(), &[vals, raised_vals].concat())
            .unwrap();
        assert_eq!(a.refresh_overrides(&s, &store), Refresh::Walked);
        assert!(a.static_render.bakes.is_empty());
        assert_eq!(a.attach.iter().map(|e| e.item).collect::<Vec<_>>(), order);
    }
}

#[test]
fn redundant_member_raise_preserves_the_cached_pose() {
    let mut s = base();
    for id in [G, Q] {
        s.items.get_mut(&id).unwrap().commands.list.clear();
    }
    let store = PayloadStore::default();
    let mut a = applier();
    let mut values = table(G, geom::IDENTITY, WHITE, true).1.repeat(3);
    values[11] = 4.0;
    values[OVERRIDE_FLOATS + 11] = 2.0;
    a.set_overrides(&[G, P], &values[..2 * OVERRIDE_FLOATS]).unwrap();
    a.apply(&s, &full_delta(&s), &store);
    assert_eq!(a.static_cache.stats(P).unwrap().state, super::static_cache::StaticState::Baked);
    let held = a.query_display_transform(&s, C1).unwrap();
    let bake = a.static_render.bakes[&P].texture;

    s.items.get_mut(&C1).unwrap().xform[4] += 40.0;
    a.apply(&s, &TxDelta { seq: 2, items_upserted: vec![C1], ..TxDelta::default() }, &store);
    assert_eq!(a.query_display_transform(&s, C1), Some(held));
    let invalidations = a.static_cache.totals().invalidations;

    values[2 * OVERRIDE_FLOATS + 11] = 4.0;
    let ids = [G, P, C1];
    for count in [3, 2] {
        a.set_overrides(&ids[..count], &values[..count * OVERRIDE_FLOATS]).unwrap();
        a.refresh_overrides(&s, &store);
        assert_eq!(a.static_cache.stats(P).unwrap().state, super::static_cache::StaticState::Baked);
        assert_eq!(a.static_cache.totals().invalidations, invalidations);
        assert_eq!(a.static_render.bakes[&P].texture, bake);
        assert_eq!(a.query_display_transform(&s, C1), Some(held));
    }
}

const LIFT: Xform = [1.0, 0.0, 0.0, 1.0, 0.0, -119.0];
const TINT: [f32; 4] = [1.0, 0.5, 0.5, 0.75];

/// The variants the game makes (P's own properties) and the override that matches each.
#[derive(Clone, Copy, Debug)]
enum Variant {
    Moved,
    Scaled,
    Hidden,
    Tinted,
}

fn scale_about(sx: f32, sy: f32, px: f32, py: f32) -> Xform {
    [sx, 0.0, 0.0, sy, px - sx * px, py - sy * py]
}

fn game(v: Variant, s: &mut ResolvedState) {
    let p = s.items.get_mut(&P).unwrap();
    match v {
        // P's parent G is a translation, so a presentation-space translation is P's own.
        Variant::Moved => p.xform[5] += -119.0,
        // About P's global (15, 200): P's local (0, 0). Godot's pivot form: scale about the
        // local pivot, as `Control` composes it.
        Variant::Scaled => p.xform = geom::mul(&p.xform, &scale_about(1.25, 1.25, 0.0, 0.0)),
        Variant::Hidden => p.visible = false,
        Variant::Tinted => p.modulate = TINT,
    }
}

fn ov(v: Variant) -> (Vec<u32>, Vec<f32>) {
    match v {
        Variant::Moved => table(P, LIFT, [1.0; 4], true),
        Variant::Scaled => table(P, scale_about(1.25, 1.25, 15.0, 200.0), [1.0; 4], true),
        Variant::Hidden => table(P, geom::IDENTITY, [1.0; 4], false),
        Variant::Tinted => table(P, geom::IDENTITY, TINT, true),
    }
}

const VARIANTS: [Variant; 4] = [
    Variant::Moved,
    Variant::Scaled,
    Variant::Hidden,
    Variant::Tinted,
];

fn variant_digest(v: Variant) -> Hash {
    let store = PayloadStore::default();
    let mut s = base();
    game(v, &mut s);
    let mut a = applier();
    a.apply(&s, &full_delta(&s), &store);
    a.paint_digest()
}

#[test]
fn override_oracle_through_the_walk() {
    let store = PayloadStore::default();
    for v in VARIANTS {
        let s = base();
        let mut b = applier();
        let (ids, vals) = ov(v);
        b.set_overrides(&ids, &vals).unwrap();
        b.apply(&s, &full_delta(&s), &store);
        assert_eq!(b.paint_digest(), variant_digest(v), "{v:?}");
    }
}

#[test]
fn override_oracle_through_the_redraw_path() {
    let store = PayloadStore::default();
    for v in VARIANTS {
        let s = base();
        let mut b = applier();
        b.apply(&s, &full_delta(&s), &store);
        b.list.consumed();
        let before = b.paint_digest();
        let (ids, vals) = ov(v);
        b.set_overrides(&ids, &vals).unwrap();
        let r = b.refresh_overrides(&s, &store);
        let want = if matches!(v, Variant::Hidden) {
            Refresh::Walked
        } else {
            Refresh::Moved
        };
        assert_eq!(r, want, "{v:?}");
        assert_eq!(b.paint_digest(), variant_digest(v), "{v:?}");
        // Damage: the rewritten rows are dirty for the executor.
        if !matches!(v, Variant::Hidden) {
            assert!(!b.list.dirty.items.is_empty(), "{v:?}: no damage");
        }
        b.list.consumed();
        // Clearing the override draws the base again.
        b.set_overrides(&[], &[]).unwrap();
        assert_ne!(b.refresh_overrides(&s, &store), Refresh::Clean);
        assert_eq!(b.paint_digest(), before, "{v:?} cleared");
        assert_eq!(b.refresh_overrides(&s, &store), Refresh::Clean);
    }
}

#[test]
fn identity_overrides_paint_nothing_new() {
    let store = PayloadStore::default();
    let s = base();
    let mut a = applier();
    a.apply(&s, &full_delta(&s), &store);
    let mut b = applier();
    let ids: Vec<u32> = s.items.keys().copied().collect();
    let mut vals = Vec::new();
    for _ in &ids {
        vals.extend_from_slice(&geom::IDENTITY);
        vals.extend_from_slice(&[1.0; 4]);
        vals.push(1.0);
        vals.push(0.0); // frozen
        vals.extend_from_slice(&[0.0; 4]); // clip outsets
    }
    b.set_overrides(&ids, &vals).unwrap();
    b.apply(&s, &full_delta(&s), &store);
    assert_eq!(a.paint_digest(), b.paint_digest());
}

/// A transform-only transaction (G moves) under an override on P: the rows-only path composes
/// the table. `override-fast-path-miss` must be caught.
fn transform_only(sabotage: OverrideSabotage) -> (Hash, Hash, u32) {
    let store = PayloadStore::default();
    let mut s = base();
    let mut b = applier();
    b.ov_sabotage = sabotage;
    let (ids, vals) = ov(Variant::Moved);
    b.set_overrides(&ids, &vals).unwrap();
    b.apply(&s, &full_delta(&s), &store);
    s.items.get_mut(&G).unwrap().xform[4] += 10.0;
    let delta = TxDelta {
        seq: 2,
        items_upserted: vec![G],
        ..TxDelta::default()
    };
    let why = b.apply(&s, &delta, &store).why;
    let mut v = base();
    game(Variant::Moved, &mut v);
    v.items.get_mut(&G).unwrap().xform[4] += 10.0;
    let mut a = applier();
    a.apply(&v, &full_delta(&v), &store);
    (a.paint_digest(), b.paint_digest(), why)
}

#[test]
fn override_follows_a_transform_only_frame() {
    let (want, got, why) = transform_only(OverrideSabotage::default());
    assert_eq!(why, 0, "the move took the rows-only path");
    assert_eq!(want, got);
    let (want, got, _) = transform_only(OverrideSabotage {
        fast_path_miss: true,
        ..Default::default()
    });
    assert_ne!(want, got, "override-fast-path-miss not caught");
}

#[test]
fn sabotage_no_inherit_is_caught_on_children() {
    let store = PayloadStore::default();
    let s = base();
    let mut b = applier();
    b.ov_sabotage.no_inherit = true;
    let (ids, vals) = ov(Variant::Moved);
    b.set_overrides(&ids, &vals).unwrap();
    b.apply(&s, &full_delta(&s), &store);
    assert_ne!(b.paint_digest(), variant_digest(Variant::Moved));
}

#[test]
fn sabotage_no_damage_is_caught_on_the_redraw_path() {
    let store = PayloadStore::default();
    let s = base();
    let mut b = applier();
    b.ov_sabotage.no_damage = true;
    b.apply(&s, &full_delta(&s), &store);
    b.list.consumed();
    let (ids, vals) = ov(Variant::Moved);
    b.set_overrides(&ids, &vals).unwrap();
    assert_eq!(b.refresh_overrides(&s, &store), Refresh::Moved);
    assert!(b.list.dirty.items.is_empty(), "override-no-damage marked damage");
}

#[test]
fn a_changed_table_waits_for_a_prepared_transaction() {
    let store = PayloadStore::default();
    let s = base();
    let mut b = applier();
    b.apply(&s, &full_delta(&s), &store);
    let delta = TxDelta {
        seq: 2,
        ..TxDelta::default()
    };
    b.prepare(&s, &delta);
    let (ids, vals) = ov(Variant::Tinted);
    b.set_overrides(&ids, &vals).unwrap();
    assert_eq!(b.refresh_overrides(&s, &store), Refresh::Deferred);
    b.apply(&s, &delta, &store);
    assert_eq!(b.paint_digest(), variant_digest(Variant::Tinted));
    assert_eq!(b.refresh_overrides(&s, &store), Refresh::Clean);
}

#[test]
fn removed_items_leave_the_table_and_reach_the_log() {
    let store = PayloadStore::default();
    let mut s = base();
    let mut b = applier();
    b.log_removed(true);
    let (ids, vals) = ov(Variant::Moved);
    b.set_overrides(&ids, &vals).unwrap();
    b.apply(&s, &full_delta(&s), &store);
    s.items.remove(&C2);
    s.items.remove(&P);
    s.items.remove(&C1);
    s.items.get_mut(&G).unwrap().children.clear();
    let delta = TxDelta {
        seq: 2,
        items_upserted: vec![G],
        items_removed: vec![P, C1, C2],
        ..TxDelta::default()
    };
    b.apply(&s, &delta, &store);
    assert_eq!(b.take_removed(), vec![P, C1, C2]);
    assert!(b.take_removed().is_empty());
    assert_eq!(b.overrides().count(), 0);
}

#[test]
fn control_rect_reads_the_layout_box_before_overrides() {
    let store = PayloadStore::default();
    let mut s = base();
    let p = s.items.get_mut(&P).unwrap();
    p.custom_rect = true;
    p.custom_rect_rect = [0.0, 0.0, 20.0, 20.0];
    s.items.get_mut(&C1).unwrap().commands.list = vec![Command::Rect {
        aa: false,
        rect: [-12.0, -13.0, 50.0, 50.0],
        color: [1.0; 4],
    }];
    let mut b = applier();
    b.viewport.global_xform = [2.0, 0.0, 0.0, 2.0, 1.0, 2.0];
    b.apply(&s, &full_delta(&s), &store);
    let control = Some([31.0, 402.0, 40.0, 40.0]);
    let subtree = Some([11.0, 382.0, 100.0, 100.0]);
    assert_eq!(b.query_item(&s, P).unwrap().rect, None);
    assert_eq!(b.query_control_rect(&s, P), control);
    assert_eq!(b.query_subtree_rect(&s, P), subtree);

    let (ids, vals) = table(P, scale_about(1.2, 1.2, 15.0, 200.0), TINT, true);
    b.set_overrides(&ids, &vals).unwrap();
    b.refresh_overrides(&s, &store);
    assert_eq!(b.query_control_rect(&s, P), control);
    assert_eq!(b.query_subtree_rect(&s, P), subtree);
}

#[test]
fn control_rect_uses_custom_rect_presence_and_the_game_draw_transform() {
    let mut s = base();
    let mut b = applier();
    assert_eq!(b.query_control_rect(&s, 99), None);
    assert_eq!(b.query_control_rect(&s, C1), None); // Draw commands alone are not a Control box.
    assert_eq!(b.query_control_rect(&s, P), None);
    let p = s.items.get_mut(&P).unwrap();
    // Controls can carry a box without the custom_rect flag, just as in pick_rect.
    p.custom_rect_rect = [0.0, 0.0, 20.0, 10.0];
    p.xform = [0.0, 1.0, -1.0, 0.0, 5.0, 0.0];
    assert_eq!(b.query_control_rect(&s, P), Some([5.0, 200.0, 10.0, 20.0]));
    s.items.get_mut(&P).unwrap().use_identity_transform = true;
    b.viewport.global_xform = [2.0, 0.0, 0.0, 3.0, 4.0, 5.0];
    assert_eq!(b.query_control_rect(&s, P), Some([4.0, 5.0, 40.0, 30.0]));
    let p = s.items.get_mut(&P).unwrap();
    p.custom_rect = true;
    p.custom_rect_rect = [0.0; 4];
    assert_eq!(b.query_control_rect(&s, P), Some([4.0, 5.0, 0.0, 0.0]));
}

#[test]
fn queries_read_the_game_state() {
    let store = PayloadStore::default();
    let s = base();
    let mut b = applier();
    let (ids, vals) = ov(Variant::Moved);
    b.set_overrides(&ids, &vals).unwrap();
    b.apply(&s, &full_delta(&s), &store);
    let f = b.query_item(&s, C1).unwrap();
    assert_eq!(f.parent, Some(P));
    assert!(f.visible);
    // G (10, 200) · P (5, 0) · C1 (2, 3): the game's, not the lifted one.
    assert_eq!(f.xform, Some([1.0, 0.0, 0.0, 1.0, 17.0, 203.0]));
    assert_eq!(f.rect, Some([17.0, 203.0, 30.0, 20.0]));
    assert_eq!(b.query_item(&s, P).unwrap().rect, None);
    assert_eq!(b.query_children(&s, P), vec![C1, C2]);
    assert_eq!(
        b.query_subtree_rect(&s, P),
        Some([17.0, 203.0, 30.0, 32.0])
    );
    assert!(b.query_item(&s, 99).is_none());
}

#[test]
fn query_parent_matches_the_item_row() {
    let s = base();
    let mut a = applier();
    a.apply(&s, &full_delta(&s), &PayloadStore::default());
    for &id in s.items.keys() {
        assert_eq!(
            a.query_parent(&s, id),
            a.query_item(&s, id).map(|f| f.parent),
            "item {id}"
        );
    }
    assert_eq!(a.query_parent(&s, 99), None);
}

#[test]
fn query_ancestry_matches_parent_walks_in_first_visit_order() {
    let s = base();
    let a = applier();
    let ids = [C2, C1, 99, G, Q, C2];
    let mut expected = Vec::new();
    let mut seen = HashSet::new();
    for id in ids {
        let mut cur = Some(id);
        while let Some(id) = cur.filter(|id| seen.insert(*id)) {
            cur = a.query_parent(&s, id).flatten();
            expected.push((id, cur));
        }
    }
    let mut out = Vec::new();
    a.query_ancestry(&s, &ids, &mut out);
    assert_eq!(out, expected);
    assert_eq!(
        out,
        [
            (C2, Some(P)),
            (P, Some(G)),
            (G, None),
            (C1, Some(P)),
            (99, None),
            (Q, None),
        ]
    );
    a.query_ancestry(&s, &[G], &mut out);
    assert_eq!(out, [(G, None)]);
}

#[test]
fn query_ancestry_limits_each_walk_and_stops_at_a_seen_id() {
    let a = applier();
    let mut s = ResolvedState::empty(13);
    let last = (1 << 16) + 1;
    for id in 1..last {
        s.items.insert(id, item(id, in_item(id + 1), vec![], None));
    }
    s.items.insert(last, item(last, in_item(1), vec![], None));
    let mut out = Vec::new();
    a.query_ancestry(&s, &[1], &mut out);
    assert_eq!(out.len(), 1 << 16);
    assert_eq!(out.last(), Some(&(last - 1, Some(last))));
    a.query_ancestry(&s, &[1, last], &mut out);
    assert_eq!(out.len(), last as usize);
    assert_eq!(out.last(), Some(&(last, Some(1))));
}

// ------------------------------------------------------------------------- I1: cheap visibility

/// `item_visible` is `query_item`'s `visible`, item by item, unknown ids None.
fn visible_agrees(b: &Applier, s: &ResolvedState) -> Vec<(Id, bool)> {
    let mut out = Vec::new();
    for id in [G, P, C1, C2, Q] {
        let q = b.query_item(s, id).map(|f| f.visible);
        assert_eq!(b.item_visible(s, id), q, "item {id}");
        out.push((id, q.unwrap()));
    }
    assert_eq!(b.item_visible(s, 99), None);
    assert!(b.query_item(s, 99).is_none());
    out
}

#[test]
fn item_visible_is_the_query_s_visible_slot() {
    let store = PayloadStore::default();
    let all = |v: bool| vec![(G, v), (P, v), (C1, v), (C2, v), (Q, v)];
    // The plain scene: every item visible.
    let s = base();
    let mut b = applier();
    b.apply(&s, &full_delta(&s), &store);
    assert_eq!(visible_agrees(&b, &s), all(true));
    // A hidden ancestor hides its subtree, not its parent or a sibling.
    let mut h = base();
    h.items.get_mut(&P).unwrap().visible = false;
    assert_eq!(
        visible_agrees(&b, &h),
        vec![(G, true), (P, false), (C1, false), (C2, false), (Q, true)]
    );
    // An ancestor outside the cull mask hides the subtree as well; a leaf's own layer only it.
    let mut m = base();
    m.items.get_mut(&P).unwrap().visibility_layer = 2;
    m.items.get_mut(&Q).unwrap().visibility_layer = 4;
    let mut bm = Applier::new(Viewport {
        cull_mask: 0x1 | 0x4,
        ..*b.viewport()
    });
    bm.apply(&m, &full_delta(&m), &store);
    assert_eq!(
        visible_agrees(&bm, &m),
        vec![(G, true), (P, false), (C1, false), (C2, false), (Q, true)]
    );
    // A detached canvas hides everything on it.
    let mut d = base();
    d.canvases.get_mut(&CANVAS).unwrap().attached = false;
    assert_eq!(visible_agrees(&b, &d), all(false));
    // A broken chain (the canvas gone) is known but not visible.
    let mut k = base();
    k.canvases.remove(&CANVAS);
    assert_eq!(visible_agrees(&b, &k), all(false));
}

#[test]
fn game_transforms_multiply_root_first() {
    // Rotated and scaled transforms, so a different multiplication order would round
    // differently: the composed transform must be the chain folded from the canvas down.
    let store = PayloadStore::default();
    let mut s = base();
    let r = |a: f32, sx: f32, tx: f32, ty: f32| -> Xform {
        let (sn, cs) = a.sin_cos();
        [cs * sx, sn * sx, -sn * 1.3, cs * 1.3, tx, ty]
    };
    s.items.get_mut(&G).unwrap().xform = r(0.37, 1.1, 10.3, 200.7);
    s.items.get_mut(&P).unwrap().xform = r(-1.21, 0.7, 5.1, 0.3);
    s.items.get_mut(&C1).unwrap().xform = r(2.9, 1.9, 2.2, 3.3);
    s.canvases.get_mut(&CANVAS).unwrap().xform = r(0.05, 0.9, 1.5, -2.5);
    let mut b = Applier::new(Viewport {
        global_xform: [1.5, 0.0, 0.0, 1.5, 0.0, 0.0],
        ..*applier().viewport()
    });
    b.apply(&s, &full_delta(&s), &store);
    let mut want = geom::mul(&b.viewport().global_xform, &s.canvases[&CANVAS].xform);
    for id in [G, P, C1] {
        want = geom::mul(&want, &s.items[&id].xform);
    }
    let f = b.query_item(&s, C1).unwrap();
    assert_eq!(f.xform.map(|x| x.map(f32::to_bits)), Some(want.map(f32::to_bits)));
}

// ------------------------------------------------------------------------- INP1: pointer mapping

fn near(a: [f32; 2], b: [f32; 2]) -> bool {
    (a[0] - b[0]).abs() < 1e-3 && (a[1] - b[1]).abs() < 1e-3
}

fn applied(
    set: Option<(Vec<u32>, Vec<f32>)>,
    sabotage: OverrideSabotage,
) -> (ResolvedState, Applier) {
    let store = PayloadStore::default();
    let s = base();
    let mut b = applier();
    b.ov_sabotage = sabotage;
    if let Some((ids, vals)) = set {
        b.set_overrides(&ids, &vals).unwrap();
    }
    b.apply(&s, &full_delta(&s), &store);
    (s, b)
}

#[test]
fn a_tap_on_a_raised_item_reaches_its_game_position() {
    // C1 is game-rect (17, 203, 30, 20): centre (32, 213). P's lift draws it 119 px higher.
    let (s, b) = applied(Some(ov(Variant::Moved)), OverrideSabotage::default());
    assert_eq!(b.hit_test(32.0, 94.0), Some(C1), "C1 is drawn raised");
    let (item, p) = b.to_game(&s, 32.0, 94.0).unwrap();
    assert_eq!(item, Some(C1));
    assert!(near(p, [32.0, 213.0]), "{p:?}");
    // Where it was before the lift nothing is drawn any more.
    assert_eq!(b.hit_test(32.0, 213.0), None);
    assert_eq!(b.to_game(&s, 32.0, 213.0), Some((None, [32.0, 213.0])));
}

#[test]
fn a_non_overridden_item_maps_to_itself() {
    let (s, b) = applied(Some(ov(Variant::Moved)), OverrideSabotage::default());
    let (item, p) = b.to_game(&s, 310.0, 20.0).unwrap();
    assert_eq!(item, Some(Q));
    assert_eq!(p, [310.0, 20.0]);
    // With no table at all, too.
    let (s, b) = applied(None, OverrideSabotage::default());
    assert_eq!(b.to_game(&s, 32.0, 213.0), Some((Some(C1), [32.0, 213.0])));
}

#[test]
fn a_scaled_override_inverts_about_its_pivot() {
    // P scaled 1.24 about its origin (G (10,200) · P (5,0) = (15, 200)): C1's game centre (32, 213)
    // is drawn at 15 + 1.24·17, 200 + 1.24·13.
    let xf = scale_about(1.24, 1.24, 15.0, 200.0);
    let (ids, vals) = table(P, xf, [1.0; 4], true);
    let (s, b) = applied(Some((ids, vals)), OverrideSabotage::default());
    let drawn = [15.0 + 1.24 * 17.0, 200.0 + 1.24 * 13.0];
    let (item, p) = b.to_game(&s, drawn[0], drawn[1]).unwrap();
    assert_eq!(item, Some(C1));
    assert!(near(p, [32.0, 213.0]), "{p:?}");
    // The drawn rect grew: x = 54 is right of C1's unscaled edge (47) and inside its scaled one.
    assert_eq!(b.hit_test(54.0, drawn[1]), Some(C1));
}

#[test]
fn the_nearest_override_composes_with_its_ancestors() {
    // P lifted, C1 itself nudged: E = O_C1 · O_P, so (0, -119) then (+5, 0) in presentation space.
    let ids = vec![P, C1];
    let mut vals = table(P, LIFT, [1.0; 4], true).1;
    vals.extend(table(C1, [1.0, 0.0, 0.0, 1.0, 5.0, 0.0], [1.0; 4], true).1);
    let (s, b) = applied(Some((ids, vals)), OverrideSabotage::default());
    let (item, p) = b.to_game(&s, 37.0, 94.0).unwrap();
    assert_eq!(item, Some(C1));
    assert!(near(p, [32.0, 213.0]), "{p:?}");
}

#[test]
fn the_topmost_item_in_draw_order_wins() {
    let store = PayloadStore::default();
    let mut s = base();
    // Q (drawn after G) now covers G's top-left corner.
    s.items.get_mut(&Q).unwrap().commands = Commands {
        list: vec![Command::Rect {
            aa: false,
            rect: [5.0, 195.0, 20.0, 20.0],
            color: [1.0; 4],
        }],
        ..Commands::default()
    };
    let mut b = applier();
    b.apply(&s, &full_delta(&s), &store);
    assert_eq!(b.hit_test(12.0, 202.0), Some(Q));
    assert_eq!(b.hit_test(7.0, 197.0), Some(Q));
    // G alone owns nothing Q does not cover here; outside both is bare clear colour.
    assert_eq!(b.hit_test(100.0, 100.0), None);
}

#[test]
fn an_ignored_overlay_passes_the_point_to_what_is_drawn_below() {
    // HIT1: Q covers G's corner; as an IGNORE item with no input ancestor (a transparent
    // overlay) it lets the point through to G, the mapping follows, and a fresh applier (a
    // coding resync) keeps the filters.
    let store = PayloadStore::default();
    let mut s = base();
    s.items.get_mut(&Q).unwrap().commands = Commands {
        list: vec![Command::Rect {
            aa: false,
            rect: [5.0, 195.0, 20.0, 20.0],
            color: [1.0; 4],
        }],
        ..Commands::default()
    };
    let mut b = applier();
    b.apply(&s, &full_delta(&s), &store);
    assert_eq!(b.pick(&s, 12.0, 202.0), Some(Q));
    b.set_hit_filters(&[Q, 999], &[HIT_IGNORE, HIT_INPUT]).unwrap();
    assert_eq!(b.hit_test(12.0, 202.0), Some(Q), "hit_test is the drawn order only");
    assert_eq!(b.pick(&s, 12.0, 202.0), Some(G));
    assert_eq!(b.to_game(&s, 12.0, 202.0), Some((Some(G), [12.0, 202.0])));
    // Where only Q is drawn, an ignored Q leaves bare clear colour.
    assert_eq!(b.pick(&s, 7.0, 197.0), None);
    let mut fresh = applier();
    fresh.inherit_overrides(&mut b);
    fresh.apply(&s, &full_delta(&s), &store);
    assert_eq!(fresh.pick(&s, 12.0, 202.0), Some(G));
    fresh.set_hit_filters(&[], &[]).unwrap();
    assert_eq!(fresh.pick(&s, 12.0, 202.0), Some(Q));
    assert!(fresh.set_hit_filters(&[Q], &[]).is_err());
    assert!(fresh.set_hit_filters(&[Q], &[7]).is_err());
}

#[test]
fn an_ignored_button_face_stands_for_its_input_ancestor() {
    // HIT1: P takes input and draws nothing (a button whose face is its children); C1, its
    // IGNORE face, is drawn over Q, which is outside P and drawn first. Godot picks P, so the
    // point reaches P, not Q; the inverse composes P's override (C1 is drawn under it).
    let store = PayloadStore::default();
    let mut s = base();
    s.items.get_mut(&Q).unwrap().commands = Commands {
        list: vec![Command::Rect {
            aa: false,
            rect: [0.0, 150.0, 200.0, 150.0],
            color: [1.0; 4],
        }],
        ..Commands::default()
    };
    s.canvases.get_mut(&CANVAS).unwrap().items = vec![Q, G];
    let mut b = applier();
    let (ids, vals) = ov(Variant::Moved);
    b.set_overrides(&ids, &vals).unwrap();
    b.apply(&s, &full_delta(&s), &store);
    // C1's game centre (32, 213) is drawn 119 px higher under P's lift.
    assert_eq!(b.pick(&s, 32.0, 94.0), Some(C1));
    b.set_hit_filters(&[P, C1], &[HIT_INPUT, HIT_IGNORE]).unwrap();
    assert_eq!(b.pick(&s, 32.0, 94.0), Some(P), "the face stands for its button");
    let (item, p) = b.to_game(&s, 32.0, 94.0).unwrap();
    assert_eq!(item, Some(P));
    assert!(near(p, [32.0, 213.0]), "{p:?}");
    // Without an input ancestor the face is an overlay: Q is drawn there (at the game spot).
    b.set_hit_filters(&[C1], &[HIT_IGNORE]).unwrap();
    assert_eq!(b.pick(&s, 32.0, 213.0), Some(Q));
    // A drawn item with no filter is the answer as drawn, even inside an input ancestor.
    b.set_hit_filters(&[P, C2], &[HIT_INPUT, HIT_IGNORE]).unwrap();
    assert_eq!(b.pick(&s, 32.0, 94.0), Some(C1), "C1 has no filter: it is the answer");
}

#[test]
fn a_hit_follows_a_transform_only_frame() {
    let store = PayloadStore::default();
    let mut s = base();
    let mut b = applier();
    let (ids, vals) = ov(Variant::Moved);
    b.set_overrides(&ids, &vals).unwrap();
    b.apply(&s, &full_delta(&s), &store);
    s.items.get_mut(&G).unwrap().xform[4] += 10.0;
    let delta = TxDelta {
        seq: 2,
        items_upserted: vec![G],
        ..TxDelta::default()
    };
    assert_eq!(b.apply(&s, &delta, &store).why, 0, "the rows-only path");
    let (item, p) = b.to_game(&s, 42.0, 94.0).unwrap();
    assert_eq!(item, Some(C1));
    assert!(near(p, [42.0, 213.0]), "{p:?}");
    assert_eq!(b.hit_test(20.0, 94.0), None);
}

#[test]
fn sabotage_inverse_skip_is_caught() {
    let (s, b) = applied(
        Some(ov(Variant::Moved)),
        OverrideSabotage {
            inverse_skip: true,
            ..Default::default()
        },
    );
    let (item, p) = b.to_game(&s, 32.0, 94.0).unwrap();
    assert_eq!(item, Some(C1));
    assert!(!near(p, [32.0, 213.0]), "inverse-skip not caught");
}

// ------------------------------------------------------------- Frozen subtree

/// A packed table of one frozen override (identity, white, visible).
pub(super) fn frozen_table(id: Id) -> (Vec<u32>, Vec<f32>) {
    let mut v = Vec::with_capacity(OVERRIDE_FLOATS);
    v.extend_from_slice(&geom::IDENTITY);
    v.extend_from_slice(&[1.0; 4]);
    v.push(1.0); // visible
    v.push(1.0); // frozen
    v.extend_from_slice(&[0.0; 4]); // clip outsets
    (vec![id], v)
}

/// The base scene with C1 drawing texture 5, and the store holding its payload. Returns the hash.
pub(super) fn tex_scene() -> (ResolvedState, PayloadStore, Hash) {
    let mut s = base();
    let hash = Hash([7; 32]);
    s.textures.insert(
        5,
        Texture {
            id: 5,
            origin: Origin::Created,
            adopted_content: None,
            kind: TextureKind::Image,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            hash: Some(hash),
            format: Some("RGBA8".into()),
            source_format: None,
            width: 8,
            height: 8,
            mipmaps: false,
            payload_bytes: 100,
            variants: Vec::new(),
            pending: Default::default(),
            size_override: None,
            viewport: None,
            target: None,
            canvas: None,
        },
    );
    let c1 = s.items.get_mut(&C1).unwrap();
    c1.commands = Commands {
        list: vec![Command::TextureRectRegion {
            tex: Some(5),
            transpose: false,
            clip_uv: false,
            rect: [0.0, 0.0, 30.0, 20.0],
            src: [0.0, 0.0, 30.0, 20.0],
            modulate: [1.0; 4],
        }],
        ..Commands::default()
    };
    let mut store = PayloadStore::default();
    store.textures.insert(
        hash,
        payloads::TexturePixels {
            width: 8,
            height: 8,
            rgba: vec![255; 256].into(),
            format: "RGBA8".into(),
            mipmaps: false,
            data_len: 256,
            encoded_len: 0,
            refetchable: false,
            released: false,
            level0_bytes: (256) as u64,
            lower: Default::default(),
            compressed: None,
            half: None,
            floats: None,
            opacity: None,
        },
    );
    (s, store, hash)
}

pub(super) fn full_delta_tex(s: &ResolvedState) -> TxDelta {
    TxDelta {
        full: true,
        canvases_upserted: vec![CANVAS],
        items_upserted: s.items.keys().copied().collect(),
        items_commands: s.items.keys().copied().collect(),
        textures_upserted: s.textures.keys().copied().collect(),
        ..TxDelta::default()
    }
}

#[test]
fn frozen_holds_records_through_change_and_removal_then_unfreeze() {
    let store = PayloadStore::default();
    let mut s = base();
    let mut b = applier();
    // The subtree is already drawn before it is frozen (the freeze holds what is there).
    b.apply(&s, &full_delta(&s), &store);
    let held = b.paint_digest();
    let (ids, vals) = frozen_table(P);
    b.set_overrides(&ids, &vals).unwrap();
    // The freeze is composed now (the redraw path), before any change arrives.
    assert_ne!(b.refresh_overrides(&s, &store), Refresh::Clean);

    // A change while frozen is skipped (the membership syncs at this apply).
    s.items.get_mut(&C1).unwrap().xform[4] += 40.0;
    b.apply(&s, &TxDelta { seq: 2, items_upserted: vec![C1], ..TxDelta::default() }, &store);
    assert!(b.frozen.contains_key(&P) && b.frozen.contains_key(&C1) && b.frozen.contains_key(&C2));
    assert_eq!(b.paint_digest(), held, "a change applied while frozen");

    // A removal while frozen is skipped: the records stay and still draw.
    s.items.remove(&P);
    s.items.remove(&C1);
    s.items.remove(&C2);
    s.items.get_mut(&G).unwrap().children.clear();
    b.apply(
        &s,
        &TxDelta { seq: 3, items_upserted: vec![G], items_removed: vec![P, C1, C2], ..TxDelta::default() },
        &store,
    );
    assert!(
        b.items.contains_key(&P) && b.items.contains_key(&C1) && b.items.contains_key(&C2),
        "held records dropped by the removal"
    );

    // Unfreezing marks the subtree changed; the next apply re-reads it from the state (which no
    // longer holds it), drops the records and matches the state's shot.
    b.set_overrides(&[], &[]).unwrap();
    b.apply(&s, &TxDelta { seq: 4, ..TxDelta::default() }, &store);
    assert!(
        !b.items.contains_key(&P) && !b.items.contains_key(&C1) && !b.items.contains_key(&C2),
        "stale records kept after unfreeze"
    );
    let mut a = applier();
    a.apply(&s, &full_delta(&s), &store);
    assert_eq!(b.paint_digest(), a.paint_digest(), "unfreeze did not match the state");
}

#[test]
fn frozen_next_apply_change_matches_unchanged_oracle_after_rewalk() {
    let store = PayloadStore::default();
    for phase in ["drawn", "prepared", "first"] {
        for change in ["xform", "commands", "both", "removed"] {
            let first = phase == "first";
            // A first apply has no lowered commands to hold; structural edits here exercise
            // the prepared path's membership in the previously painted tree.
            if (first && change != "xform") || (phase != "prepared" && change == "removed") {
                continue;
            }
            let original = base();
            let mut changed = original.clone();
            let mut delta = TxDelta {
                seq: 2,
                items_upserted: vec![C1],
                ..TxDelta::default()
            };
            if matches!(change, "xform" | "both") {
                changed.items.get_mut(&C1).unwrap().xform[4] += 40.0;
            }
            if matches!(change, "commands" | "both") {
                let child = changed.items.get_mut(&C1).unwrap();
                child.commands = Commands::default();
                child.content_version += 1;
                delta.items_commands = vec![C1];
            }
            if change == "removed" {
                changed.items.get_mut(&P).unwrap().children = vec![C2];
                delta.items_upserted.push(P);
                changed.items.remove(&C1);
                delta.items_upserted = vec![P];
                delta.items_removed = vec![C1];
            }
            if first {
                delta = full_delta(&changed);
                delta.seq = 2;
            }
            let unchanged_delta = if first {
                TxDelta {
                    seq: 2,
                    ..full_delta(&original)
                }
            } else {
                TxDelta {
                    seq: 2,
                    ..TxDelta::default()
                }
            };
            let mut actual = applier();
            let mut oracle = applier();
            let (ids, vals) = frozen_table(P);
            for (ap, accepted, tx) in [
                (&mut actual, &changed, &delta),
                (&mut oracle, &original, &unchanged_delta),
            ] {
                if !first {
                    ap.apply(&original, &full_delta(&original), &store);
                }
                if phase == "prepared" {
                    ap.prepare(accepted, tx);
                }
                ap.set_overrides(&ids, &vals).unwrap();
                // gsw-rs refreshes with the accepted state after prepare, before apply.
                let refresh_state = if phase == "prepared" {
                    accepted
                } else {
                    &original
                };
                let refresh = ap.refresh_overrides(refresh_state, &store);
                if phase != "drawn" {
                    assert_eq!(refresh, Refresh::Deferred);
                }
                ap.apply(accepted, tx, &store);
            }
            assert_eq!(
                actual.paint_digest(),
                oracle.paint_digest(),
                "FRZ bug (a): next apply changed frozen display, phase={phase}, change={change}"
            );
            for scaled in [false, true] {
                let mut vp = *oracle.viewport();
                if scaled {
                    vp.width /= 2;
                    vp.height /= 2;
                    vp.global_xform = [0.5, 0.0, 0.0, 0.5, 0.0, 0.0];
                }
                actual.set_viewport(vp);
                oracle.set_viewport(vp);
                assert!(actual.reapply(&changed, &store));
                assert!(oracle.reapply(&original, &store));
                assert_eq!(
                    actual.paint_digest(), oracle.paint_digest(),
                    "FRZ bug (a): rewalk changed frozen display, phase={phase}, change={change}, scaled={scaled}"
                );
            }
        }
    }
}

#[test]
fn frozen_prepared_membership_uses_applied_children() {
    let original = base();
    let store = PayloadStore::default();
    for removed in [false, true] {
        let mut accepted = original.clone();
        accepted.items.get_mut(&P).unwrap().children = vec![C2];
        let mut delta = TxDelta {
            seq: 2,
            items_upserted: vec![P],
            ..TxDelta::default()
        };
        if removed {
            accepted.items.remove(&C1);
            delta.items_removed = vec![C1];
        } else {
            accepted.items.get_mut(&C1).unwrap().parent = Some(in_item(G));
            accepted.items.get_mut(&G).unwrap().children.push(C1);
            delta.items_upserted.extend([G, C1]);
        }
        let mut ap = applier();
        ap.apply(&original, &full_delta(&original), &store);
        ap.prepare(&accepted, &delta);
        let (ids, vals) = frozen_table(P);
        ap.set_overrides(&ids, &vals).unwrap();
        assert_eq!(ap.refresh_overrides(&accepted, &store), Refresh::Deferred);
        for id in [P, C1, C2] {
            assert_eq!(
                ap.frozen.get(&id),
                Some(&P),
                "prepared member {id}, removed={removed}"
            );
            assert_eq!(
                ap.frozen_display.get(&id),
                Some(&crate::tweens::Display::host(&original.items[&id]))
            );
        }
    }
}

/// `set_overrides` followed directly by `apply` (no refresh between) captures the freeze at that
/// apply's membership sync. It should capture the painted tree, not the transaction's state.
#[test]
#[ignore = "known gap: set_overrides then apply with no refresh captures the accepted state; a fix needs the drawn child edges recorded at apply time"]
fn frozen_unrefreshed_apply_captures_the_painted_state() {
    let store = PayloadStore::default();
    for change in ["xform", "removed", "reparented"] {
        let original = base();
        let mut changed = original.clone();
        let mut delta = TxDelta {
            seq: 2,
            items_upserted: vec![C1],
            ..TxDelta::default()
        };
        match change {
            "xform" => changed.items.get_mut(&C1).unwrap().xform[4] += 40.0,
            "removed" => {
                changed.items.get_mut(&P).unwrap().children = vec![C2];
                changed.items.remove(&C1);
                delta.items_upserted = vec![P];
                delta.items_removed = vec![C1];
            }
            _ => {
                changed.items.get_mut(&P).unwrap().children = vec![C2];
                changed.items.get_mut(&C1).unwrap().parent = Some(in_item(G));
                changed.items.get_mut(&G).unwrap().children.push(C1);
                delta.items_upserted = vec![G, P, C1];
            }
        }
        let unchanged = TxDelta {
            seq: 2,
            ..TxDelta::default()
        };
        let (ids, vals) = frozen_table(P);
        let mut actual = applier();
        let mut oracle = applier();
        for (ap, state, tx) in [
            (&mut actual, &changed, &delta),
            (&mut oracle, &original, &unchanged),
        ] {
            ap.apply(&original, &full_delta(&original), &store);
            ap.set_overrides(&ids, &vals).unwrap();
            ap.apply(state, tx, &store);
        }
        for id in [P, C1, C2] {
            assert_eq!(actual.frozen.get(&id), Some(&P), "member {id}, change={change}");
            assert_eq!(
                actual.frozen_display.get(&id),
                Some(&crate::tweens::Display::host(&original.items[&id])),
                "member {id} display, change={change}"
            );
        }
        // A live member the host moves out is drawn under its new live parent (live edges come
        // from the host); only its held record and display are checked here.
        if change == "reparented" {
            continue;
        }
        assert_eq!(
            actual.paint_digest(),
            oracle.paint_digest(),
            "the unrefreshed freeze took the host change, change={change}"
        );
        for scaled in [false, true] {
            let mut vp = *oracle.viewport();
            if scaled {
                vp.width /= 2;
                vp.height /= 2;
                vp.global_xform = [0.5, 0.0, 0.0, 0.5, 0.0, 0.0];
            }
            actual.set_viewport(vp);
            oracle.set_viewport(vp);
            assert!(actual.reapply(&changed, &store));
            assert!(oracle.reapply(&original, &store));
            assert_eq!(
                actual.paint_digest(),
                oracle.paint_digest(),
                "rewalk after the unrefreshed freeze, change={change}, scaled={scaled}"
            );
        }
    }
}

/// A table of hold rows: `(id, mode)`, mode 1 frozen, 2 cached (identity, white, visible).
fn hold_rows(rows: &[(Id, f32)]) -> (Vec<u32>, Vec<f32>) {
    let mut ids = Vec::new();
    let mut vals = Vec::new();
    for &(id, mode) in rows {
        let (i, mut v) = frozen_table(id);
        v[11] = mode;
        ids.extend(i);
        vals.extend(v);
    }
    (ids, vals)
}

/// A child the host moved out of a frozen subtree is drawn by the host's edges, outside it.
/// Freezing an ancestor of its old parent later must not hold it again, whatever table changes
/// come between and whether or not a refresh composes the last one. Row e keeps an unbaked
/// cached root in the table, which re-syncs the membership at every apply.
#[test]
fn a_child_moved_out_of_a_freeze_is_not_held_by_a_later_ancestor_freeze() {
    for row in ["a", "b", "c", "d", "e"] {
        let store = PayloadStore::default();
        let mut s = base();
        let mut b = applier();
        b.apply(&s, &full_delta(&s), &store);
        let cached: &[(Id, f32)] = if row == "e" { &[(Q, 2.0)] } else { &[] };
        let table = |b: &mut Applier, frozen: &[Id]| {
            let mut rows: Vec<(Id, f32)> = frozen.iter().map(|&id| (id, 1.0)).collect();
            rows.extend_from_slice(cached);
            let (ids, vals) = hold_rows(&rows);
            b.set_overrides(&ids, &vals).unwrap();
        };
        table(&mut b, &[P]);
        b.refresh_overrides(&s, &store);

        // The host moves C1 from P to the canvas.
        s.items.get_mut(&P).unwrap().children = vec![C2];
        s.items.get_mut(&C1).unwrap().parent = Some(Parent {
            kind: ParentKind::Canvas,
            id: CANVAS,
        });
        s.canvases.get_mut(&CANVAS).unwrap().items.push(C1);
        b.apply(
            &s,
            &TxDelta { seq: 2, items_upserted: vec![C1, P], canvases_upserted: vec![CANVAS], ..TxDelta::default() },
            &store,
        );

        match row {
            "a" | "e" => {
                table(&mut b, &[G]);
                b.refresh_overrides(&s, &store);
            }
            "b" => {
                table(&mut b, &[]);
                b.refresh_overrides(&s, &store);
                table(&mut b, &[G]);
                b.refresh_overrides(&s, &store);
            }
            "c" => {
                table(&mut b, &[G, P]);
                b.refresh_overrides(&s, &store);
                table(&mut b, &[G]);
                b.refresh_overrides(&s, &store);
            }
            _ => table(&mut b, &[G]),
        }
        s.items.get_mut(&C1).unwrap().xform[4] = 42.0;
        b.apply(&s, &TxDelta { seq: 3, items_upserted: vec![C1], ..TxDelta::default() }, &store);
        assert!(!b.frozen.contains_key(&C1), "row {row}: the moved-out child is held");
        assert_eq!(b.hit_test(4., 6.), None, "row {row}: the child drew at its old pose");
        assert_eq!(b.hit_test(44., 6.), Some(C1), "row {row}: the host move did not draw");
    }
}

/// Moves the painted Q from the canvas under `parent`, a member of a frozen subtree: the host's
/// upsert is held, so Q keeps its record.
fn move_q_under(b: &mut Applier, s: &mut ResolvedState, store: &PayloadStore, parent: Id, seq: i64) {
    s.canvases.get_mut(&CANVAS).unwrap().items = vec![G];
    s.items.get_mut(&Q).unwrap().parent = Some(in_item(parent));
    s.items.get_mut(&parent).unwrap().children.push(Q);
    let mut ups = vec![parent, Q];
    ups.sort_unstable();
    b.apply(
        s,
        &TxDelta { seq, items_upserted: ups, canvases_upserted: vec![CANVAS], ..TxDelta::default() },
        store,
    );
}

/// The host removes Q (no upsert of Q first); a held member keeps its record.
fn remove_q(b: &mut Applier, s: &mut ResolvedState, store: &PayloadStore, parent: Id, seq: i64) {
    s.items.remove(&Q);
    s.items.get_mut(&parent).unwrap().children.retain(|id| *id != Q);
    b.apply(
        s,
        &TxDelta { seq, items_upserted: vec![parent], items_removed: vec![Q], ..TxDelta::default() },
        store,
    );
}

fn set_frozen(b: &mut Applier, roots: &[Id]) {
    let mut all_ids = Vec::new();
    let mut all_vals = Vec::new();
    for &id in roots {
        let (i, v) = frozen_table(id);
        all_ids.extend(i);
        all_vals.extend(v);
    }
    b.set_overrides(&all_ids, &all_vals).unwrap();
}

/// An item the host placed under a frozen root while it was frozen stays held when a refresh
/// re-syncs the membership from the painted records for another root's freeze: the frozen root's
/// held record does not list it, its host parent chain does.
#[test]
fn a_moved_in_member_stays_held_when_another_root_freezes() {
    for then in ["removed", "moved"] {
        let store = PayloadStore::default();
        let mut s = base();
        let mut b = applier();
        b.apply(&s, &full_delta(&s), &store);
        freeze(&mut b, &s, &store, &[P], 2);
        move_q_under(&mut b, &mut s, &store, P, 3);
        assert_eq!(b.frozen.get(&Q), Some(&P), "{then}: the moved-in item is not held");
        let before = b.paint_digest();
        set_frozen(&mut b, &[P, C2]);
        b.refresh_overrides(&s, &store);
        assert_eq!(b.frozen.get(&Q), Some(&P), "{then}: the re-sync dropped the held item");
        if then == "removed" {
            b.log_removed(true);
            remove_q(&mut b, &mut s, &store, P, 4);
            assert!(b.items.contains_key(&Q), "the held record was dropped by the removal");
            assert!(b.take_removed().is_empty(), "the held item reached the removal log");
        } else {
            s.items.get_mut(&Q).unwrap().xform[4] += 20.0;
            b.apply(&s, &TxDelta { seq: 4, items_upserted: vec![Q], ..TxDelta::default() }, &store);
            let mut vp = *b.viewport();
            vp.width /= 2;
            b.set_viewport(vp);
            assert!(b.reapply(&s, &store));
            vp.width *= 2;
            b.set_viewport(vp);
            assert!(b.reapply(&s, &store));
            assert_eq!(b.paint_digest(), before, "the host move showed after the re-sync");
        }
    }
}

/// Unfreezing a nested root keeps what the host placed under it held by the still-frozen
/// outer root.
#[test]
fn a_moved_in_member_stays_held_when_its_nested_root_unfreezes() {
    let store = PayloadStore::default();
    let mut s = base();
    let mut b = applier();
    b.apply(&s, &full_delta(&s), &store);
    freeze(&mut b, &s, &store, &[P, C2], 2);
    move_q_under(&mut b, &mut s, &store, C2, 3);
    assert!(b.frozen.contains_key(&Q), "the moved-in item is not held");
    set_frozen(&mut b, &[P]);
    b.refresh_overrides(&s, &store);
    assert_eq!(b.frozen.get(&Q), Some(&P), "the nested unfreeze dropped the held item");
    b.log_removed(true);
    remove_q(&mut b, &mut s, &store, C2, 4);
    assert!(b.items.contains_key(&Q), "the held record was dropped by the removal");
    assert!(b.take_removed().is_empty(), "the held item reached the removal log");
}

#[test]
fn frozen_host_removal_matches_unchanged_oracle_after_rewalk() {
    let store = PayloadStore::default();
    for case in ["subtree", "canvas-root", "child", "group", "empty-group"] {
        let mut original = base();
        if case.ends_with("group") {
            let commands = original.items[&C1].commands.clone();
            let parent = original.items.get_mut(&P).unwrap();
            parent.canvas_group = Some(CanvasGroup {
                mode: CanvasGroupMode::Transparent,
                clear_margin: 0.0,
                fit_empty: true,
                fit_margin: 0.0,
                blur_mipmaps: false,
            });
            if case == "group" {
                parent.commands = commands;
            }
        }
        let mut removed = original.clone();
        let mut actual = applier();
        let mut oracle = applier();
        let root = if case == "canvas-root" { G } else { P };
        for ap in [&mut actual, &mut oracle] {
            ap.apply(&original, &full_delta(&original), &store);
            // Capture before the removal, isolating deletion from late capture.
            freeze(ap, &original, &store, &[root], 2);
        }
        let (removed_ids, upserted) = match case {
            "canvas-root" => {
                removed.canvases.get_mut(&CANVAS).unwrap().items = vec![Q];
                (vec![G, P, C1, C2], Vec::new())
            }
            "child" => {
                removed.items.get_mut(&P).unwrap().children = vec![C2];
                (vec![C1], vec![P])
            }
            _ => {
                removed.items.get_mut(&G).unwrap().children.clear();
                (vec![P, C1, C2], vec![G])
            }
        };
        for id in &removed_ids {
            removed.items.remove(id);
        }
        actual.apply(
            &removed,
            &TxDelta {
                seq: 3,
                canvases_upserted: if case == "canvas-root" {
                    vec![CANVAS]
                } else {
                    Vec::new()
                },
                items_upserted: upserted,
                items_removed: removed_ids,
                ..TxDelta::default()
            },
            &store,
        );
        oracle.apply(
            &original,
            &TxDelta {
                seq: 3,
                ..TxDelta::default()
            },
            &store,
        );
        assert_eq!(
            actual.paint_digest(),
            oracle.paint_digest(),
            "FRZ bug (b): host removal changed frozen display, case={case}"
        );
        for scaled in [false, true] {
            let mut vp = *oracle.viewport();
            if scaled {
                vp.width /= 2;
                vp.height /= 2;
                vp.global_xform = [0.5, 0.0, 0.0, 0.5, 0.0, 0.0];
            }
            actual.set_viewport(vp);
            oracle.set_viewport(vp);
            assert!(actual.reapply(&removed, &store));
            assert!(oracle.reapply(&original, &store));
            assert_eq!(
                actual.paint_digest(),
                oracle.paint_digest(),
                "FRZ bug (b): rewalk changed frozen display, case={case}, scaled={scaled}"
            );
        }
        // Clearing the freeze must release the restored edges as well as the held records.
        actual.set_overrides(&[], &[]).unwrap();
        actual.apply(
            &removed,
            &TxDelta {
                seq: 4,
                ..TxDelta::default()
            },
            &store,
        );
        let mut fresh = Applier::new(*actual.viewport());
        fresh.apply(&removed, &full_delta(&removed), &store);
        assert_eq!(
            actual.paint_digest(),
            fresh.paint_digest(),
            "unfreeze, case={case}"
        );
    }
}


#[test]
fn frozen_removed_members_follow_live_ancestor_move_and_redraw() {
    let store = PayloadStore::default();
    for (canvas_root, redraw) in [(false, false), (true, false), (false, true)] {
        let mut original = base();
        let mut removed = original.clone();
        let mut actual = applier();
        let mut oracle = applier();
        let root = if canvas_root { G } else { P };
        for ap in [&mut actual, &mut oracle] {
            ap.apply(&original, &full_delta(&original), &store);
            freeze(ap, &original, &store, &[root], 2);
        }
        let mut removed_ids = vec![P, C1, C2];
        let mut removal = TxDelta {
            seq: 3,
            ..TxDelta::default()
        };
        if canvas_root {
            removed_ids.push(G);
            removed.canvases.get_mut(&CANVAS).unwrap().items = vec![Q];
            removal.canvases_upserted = vec![CANVAS];
        } else {
            removed.items.get_mut(&G).unwrap().children.clear();
            removal.items_upserted = vec![G];
        }
        for id in &removed_ids {
            removed.items.remove(id);
        }
        removal.items_removed = removed_ids;
        actual.apply(&removed, &removal, &store);
        oracle.apply(
            &original,
            &TxDelta {
                seq: 3,
                ..TxDelta::default()
            },
            &store,
        );
        assert_eq!(actual.paint_digest(), oracle.paint_digest(), "before move");
        if redraw {
            // A non-frozen override on the live ancestor must move the held subtree.
            let ancestor = G;
            let (mut ids, mut vals) = frozen_table(root);
            let (extra_ids, extra_vals) = table(ancestor, LIFT, TINT, true);
            ids.extend(extra_ids);
            vals.extend(extra_vals);
            for (ap, state) in [(&mut actual, &removed), (&mut oracle, &original)] {
                ap.set_overrides(&ids, &vals).unwrap();
                ap.refresh_overrides(state, &store);
            }
        } else {
            let mut movement = TxDelta {
                seq: 4,
                ..TxDelta::default()
            };
            if canvas_root {
                for state in [&mut removed, &mut original] {
                    state.canvases.get_mut(&CANVAS).unwrap().xform[4] += 1.0;
                }
                movement.canvases_upserted = vec![CANVAS];
            } else {
                for state in [&mut removed, &mut original] {
                    state.items.get_mut(&G).unwrap().xform[4] += 1.0;
                }
                movement.items_upserted = vec![G];
            }
            actual.apply(&removed, &movement, &store);
            oracle.apply(&original, &movement, &store);
        }
        assert_eq!(
            actual.paint_digest(),
            oracle.paint_digest(),
            "removed frozen members missed movement, canvas_root={canvas_root}, redraw={redraw}"
        );
        for scaled in [false, true] {
            let mut vp = *oracle.viewport();
            if scaled {
                vp.width /= 2;
                vp.height /= 2;
                vp.global_xform = [0.5, 0.0, 0.0, 0.5, 0.0, 0.0];
            }
            for (ap, state) in [(&mut actual, &removed), (&mut oracle, &original)] {
                ap.set_viewport(vp);
                assert!(ap.reapply(state, &store));
            }
            assert_eq!(
                actual.paint_digest(),
                oracle.paint_digest(),
                "rewalk, canvas_root={canvas_root}, redraw={redraw}, scaled={scaled}"
            );
        }
    }
}

#[test]
fn sabotage_frozen_still_applies_is_caught() {
    let store = PayloadStore::default();
    let mut s = base();
    let mut b = applier();
    b.apply(&s, &full_delta(&s), &store);
    let held = b.paint_digest();
    let (ids, vals) = frozen_table(P);
    b.set_overrides(&ids, &vals).unwrap();
    b.ov_sabotage.frozen_still_applies = true;
    assert_ne!(b.refresh_overrides(&s, &store), Refresh::Clean);
    s.items.get_mut(&C1).unwrap().xform[4] += 40.0;
    b.apply(&s, &TxDelta { seq: 2, items_upserted: vec![C1], ..TxDelta::default() }, &store);
    assert_ne!(b.paint_digest(), held, "frozen-still-applies not caught");
}

#[test]
fn sabotage_frozen_still_applies_matches_browser_sequence() {
    let store = PayloadStore::default();
    let mut state = base();
    state.seq = 1;
    for id in [G, P, C1, C2, Q] {
        state.items.get_mut(&id).unwrap().origin = Origin::Adopted;
    }
    let first = TxDelta {
        seq: state.seq,
        ..full_delta(&state)
    };
    let mut sabotaged = applier();
    sabotaged.ov_sabotage.frozen_still_applies = true;
    let mut unfrozen = applier();
    for ap in [&mut sabotaged, &mut unfrozen] {
        ap.prepare(&state, &first);
        ap.apply(&state, &first, &store);
    }
    let rest = unfrozen.paint_digest();

    // The fixture deletes a child before moving the parent. The browser can refresh the
    // freeze after accepting the deletion, while the original children are still painted.
    state.seq = 2;
    state.items.get_mut(&P).unwrap().children = vec![C1];
    state.items.remove(&C2);
    let removal = TxDelta {
        seq: state.seq,
        items_upserted: vec![P],
        items_removed: vec![C2],
        ..TxDelta::default()
    };
    for ap in [&mut sabotaged, &mut unfrozen] {
        ap.prepare(&state, &removal);
    }
    let (ids, vals) = frozen_table(P);
    sabotaged.set_overrides(&ids, &vals).unwrap();
    assert_eq!(
        sabotaged.refresh_overrides(&state, &store),
        Refresh::Deferred
    );
    assert_eq!(sabotaged.paint_digest(), rest);
    for ap in [&mut sabotaged, &mut unfrozen] {
        ap.apply(&state, &removal, &store);
    }
    let before_move = unfrozen.paint_digest();

    state.seq = 3;
    state.items.get_mut(&P).unwrap().xform[4] += 10.0;
    let movement = TxDelta {
        seq: state.seq,
        items_upserted: vec![P],
        ..TxDelta::default()
    };
    let apply_move = |ap: &mut Applier| {
        ap.prepare(&state, &movement);
        ap.apply(&state, &movement, &store).why
    };
    assert_eq!(apply_move(&mut unfrozen), 0);
    let why = apply_move(&mut sabotaged);
    assert_ne!(
        unfrozen.paint_digest(),
        before_move,
        "the host move must paint"
    );
    assert_eq!(
        sabotaged.items[&C1].draw_xform,
        unfrozen.items[&C1].draw_xform
    );
    assert_eq!(
        sabotaged.paint_digest(),
        unfrozen.paint_digest(),
        "the sabotaged freeze must paint the host move without the deleted child"
    );
    assert_eq!(why, 0, "the parent move must take the rows-only path");
}

#[test]
fn unfreeze_reapplies_a_skipped_change() {
    let store = PayloadStore::default();
    let mut s = base();
    let mut b = applier();
    b.apply(&s, &full_delta(&s), &store);
    let held = b.paint_digest();
    let (ids, vals) = frozen_table(P);
    b.set_overrides(&ids, &vals).unwrap();
    assert_ne!(b.refresh_overrides(&s, &store), Refresh::Clean);

    s.items.get_mut(&C1).unwrap().xform[4] += 40.0;
    b.apply(&s, &TxDelta { seq: 2, items_upserted: vec![C1], ..TxDelta::default() }, &store);
    assert_eq!(b.paint_digest(), held, "the change applied while frozen");

    // Unfreeze: the skipped change is re-read from the (current) state.
    b.set_overrides(&[], &[]).unwrap();
    b.apply(&s, &TxDelta { seq: 3, ..TxDelta::default() }, &store);
    let mut a = applier();
    a.apply(&s, &full_delta(&s), &store);
    assert_eq!(b.paint_digest(), a.paint_digest(), "the skipped change was not re-applied");
    assert_ne!(b.paint_digest(), held, "the change never landed");
}

#[test]
fn frozen_payloads_survive_and_frozen_sweeps_drops_them() {
    let (mut s, store, hash) = tex_scene();
    let mut b = applier();
    b.apply(&s, &full_delta_tex(&s), &store);
    assert!(b.referenced_payload_hashes().contains(&hash), "the texture is not resident");
    let (ids, vals) = frozen_table(P);
    b.set_overrides(&ids, &vals).unwrap();
    assert_ne!(b.refresh_overrides(&s, &store), Refresh::Clean);
    // A change while frozen syncs the membership (the subtree is still in the state).
    s.items.get_mut(&C1).unwrap().xform[4] += 40.0;
    b.apply(&s, &TxDelta { seq: 2, items_upserted: vec![C1], ..TxDelta::default() }, &store);

    // Remove the frozen subtree and its now-unreferenced texture: the held record keeps the
    // texture resident, so the retention sweep keeps its payload.
    s.items.remove(&P);
    s.items.remove(&C1);
    s.items.remove(&C2);
    s.items.get_mut(&G).unwrap().children.clear();
    s.textures.remove(&5);
    b.apply(
        &s,
        &TxDelta {
            seq: 3,
            items_upserted: vec![G],
            items_removed: vec![P, C1, C2],
            textures_removed: vec![5],
            ..TxDelta::default()
        },
        &store,
    );
    assert!(
        b.referenced_payload_hashes().contains(&hash),
        "the frozen subtree's payload was dropped by the retention sweep"
    );

    // The sabotage drops it: the sweep no longer reports the held payload.
    let mut c = applier();
    c.ov_sabotage.frozen_sweeps = true;
    let (s2, store2, hash2) = tex_scene();
    c.apply(&s2, &full_delta_tex(&s2), &store2);
    let (ids2, vals2) = frozen_table(P);
    c.set_overrides(&ids2, &vals2).unwrap();
    assert_ne!(c.refresh_overrides(&s2, &store2), Refresh::Clean);
    let mut s2 = s2;
    s2.items.get_mut(&C1).unwrap().xform[4] += 40.0;
    c.apply(&s2, &TxDelta { seq: 2, items_upserted: vec![C1], ..TxDelta::default() }, &store2);
    s2.items.remove(&P);
    s2.items.remove(&C1);
    s2.items.remove(&C2);
    s2.items.get_mut(&G).unwrap().children.clear();
    s2.textures.remove(&5);
    c.apply(
        &s2,
        &TxDelta {
            seq: 3,
            items_upserted: vec![G],
            items_removed: vec![P, C1, C2],
            textures_removed: vec![5],
            ..TxDelta::default()
        },
        &store2,
    );
    assert!(
        !c.referenced_payload_hashes().contains(&hash2),
        "frozen-sweeps was not caught"
    );
}

// ------------------------------------------- B2: freeze across a rebuild, held members, order

/// Freeze `id` on `b` (the table, composed now) and sync the membership with an empty patch.
fn freeze(b: &mut Applier, s: &ResolvedState, store: &PayloadStore, ids: &[Id], seq: i64) {
    let mut all_ids = Vec::new();
    let mut all_vals = Vec::new();
    for &id in ids {
        let (i, v) = frozen_table(id);
        all_ids.extend(i);
        all_vals.extend(v);
    }
    b.set_overrides(&all_ids, &all_vals).unwrap();
    b.refresh_overrides(s, store);
    b.apply(s, &TxDelta { seq, ..TxDelta::default() }, store);
}

/// A coding resync's rebuild (gsw-rs `live_rebuild`): a fresh applier inherits the table and
/// applies the full transaction that ends the resync.
fn rebuild(old: &mut Applier, s: &ResolvedState, store: &PayloadStore) -> Applier {
    old.reset_tweens_for_resync();
    let mut a = applier();
    a.inherit_overrides(old);
    a.apply(s, &full_delta(s), store);
    a
}

#[test]
fn a_freeze_survives_a_coding_rebuild() {
    let store = PayloadStore::default();
    let mut s = base();
    let mut b = applier();
    b.apply(&s, &full_delta(&s), &store);
    freeze(&mut b, &s, &store, &[P], 2);
    // A change outside the frozen subtree applies.
    s.items.get_mut(&Q).unwrap().xform[4] += 7.0;
    b.apply(&s, &TxDelta { seq: 3, items_upserted: vec![Q], ..TxDelta::default() }, &store);
    let before = b.paint_digest();

    // The rebuild draws the frozen subtree (from the state at the resync, here unchanged).
    let mut c = rebuild(&mut b, &s, &store);
    assert!(c.items.contains_key(&C1) && c.items.contains_key(&C2), "held items not drawn");
    assert_eq!(c.paint_digest(), before, "the frozen picture was lost across the rebuild");
    assert!(c.frozen.contains_key(&P) && c.frozen.contains_key(&C1), "membership lost");

    // And holds from there: a later host change under P is skipped.
    s.items.get_mut(&C1).unwrap().xform[4] += 40.0;
    c.apply(&s, &TxDelta { seq: 4, items_upserted: vec![C1], ..TxDelta::default() }, &store);
    assert_eq!(c.paint_digest(), before, "a change applied after the rebuild while frozen");

    // A subtree the host changed while frozen shows the host's state at the resync.
    let d = rebuild(&mut c, &s, &store);
    let mut oracle = applier();
    oracle.apply(&s, &full_delta(&s), &store);
    assert_eq!(d.paint_digest(), oracle.paint_digest(), "the rebuild did not show the state");
}

/// The base scene with C1 drawing mesh 5 (one triangle). Returns the store and the mesh's
/// surface hash.
pub(super) fn mesh_scene() -> (ResolvedState, PayloadStore, Hash) {
    use super::payloads::{mesh_geometry, MeshBuffers};
    let mut s = base();
    let h = Hash([9; 32]);
    s.meshes.insert(
        5,
        Mesh {
            id: 5,
            origin: Origin::Created,
            adopted_content: None,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            custom_aabb: [0.0; 6],
            surfaces: vec![MeshSurface {
                hash: Some(h),
                body_sha256: None,
                payload_bytes: 0,
                primitive: Primitive::Triangles,
                format: 1 | (1 << 3),
                vertex_count: 3,
                index_count: 0,
            }],
        },
    );
    s.items.get_mut(&C1).unwrap().commands = Commands {
        list: vec![Command::Mesh {
            mesh: 5,
            tex: None,
            transform: geom::IDENTITY,
            modulate: [1.0; 4],
        }],
        ..Commands::default()
    };
    let points: [[f32; 2]; 3] = [[0.0, 0.0], [8.0, 0.0], [0.0, 8.0]];
    let vertex: Vec<u8> = points
        .iter()
        .flat_map(|p| p.iter().flat_map(|v| v.to_le_bytes()))
        .collect();
    let attribute: Vec<u8> = points.iter().flat_map(|_| [51, 51, 51, 255]).collect();
    let mut store = PayloadStore::default();
    store.meshes.insert(
        h,
        mesh_geometry(
            Primitive::Triangles,
            1 | (1 << 3),
            [0.0; 6],
            3,
            0,
            MeshBuffers {
                vertex: &vertex,
                attribute: &attribute,
                skin: &[],
                index: &[],
                uv_scale: [0.0; 4],
            },
        )
        .unwrap(),
    );
    (s, store, h)
}

#[test]
fn a_held_member_without_a_state_entry_survives_another_freeze() {
    let (mut s, store, h) = mesh_scene();
    let mut b = applier();
    b.apply(&s, &full_delta(&s), &store);
    assert!(b.referenced_payload_hashes().contains(&h), "the mesh is not resident");
    freeze(&mut b, &s, &store, &[P], 2);
    // The host removes C1 and its mesh: the held record keeps the mesh resident.
    s.items.remove(&C1);
    s.items.get_mut(&P).unwrap().children = vec![C2];
    s.meshes.remove(&5);
    b.apply(
        &s,
        &TxDelta { seq: 3, items_upserted: vec![P], items_removed: vec![C1], ..TxDelta::default() },
        &store,
    );
    assert!(b.items.contains_key(&C1) && b.referenced_payload_hashes().contains(&h));
    // Freezing another root re-syncs the membership: C1 (no state entry, its record held under
    // the still-frozen P) stays a member, so its mesh stays resident while its record draws.
    freeze(&mut b, &s, &store, &[P, Q], 4);
    assert!(b.frozen.contains_key(&C1), "the held member left the membership");
    assert!(b.items.contains_key(&C1), "the held record was dropped");
    assert!(
        b.referenced_payload_hashes().contains(&h),
        "the held record's mesh was freed by another freeze"
    );
    // Unfreezing P (Q still frozen) releases C1: its record and mesh go.
    freeze(&mut b, &s, &store, &[Q], 5);
    assert!(!b.frozen.contains_key(&C1) && !b.items.contains_key(&C1));
    assert!(!b.referenced_payload_hashes().contains(&h), "the released mesh stayed");
}

#[test]
fn a_grandchild_added_with_its_parent_under_a_frozen_root_is_held_in_any_order() {
    // X under P and Y under X arrive in one transaction; the ids decide `items_upserted` order.
    for (x, y) in [(40, 30), (30, 40)] {
        let store = PayloadStore::default();
        let mut s = base();
        let mut b = applier();
        b.apply(&s, &full_delta(&s), &store);
        freeze(&mut b, &s, &store, &[P], 2);
        let held = b.paint_digest();
        let mut xi = item(x, in_item(P), vec![y], Some([50.0, 50.0, 10.0, 10.0]));
        xi.draw_index = 100;
        let yi = item(y, in_item(x), vec![], Some([70.0, 70.0, 10.0, 10.0]));
        s.items.insert(x, xi);
        s.items.insert(y, yi);
        s.items.get_mut(&P).unwrap().children.push(x);
        let mut ups = vec![P, x, y];
        ups.sort_unstable();
        b.apply(&s, &TxDelta { seq: 3, items_upserted: ups, ..TxDelta::default() }, &store);
        assert!(
            b.frozen.contains_key(&x) && b.frozen.contains_key(&y),
            "({x}, {y}): new items under a frozen root not held"
        );
        assert!(!b.items.contains_key(&y), "({x}, {y}): the grandchild was drawn");
        assert_eq!(b.paint_digest(), held, "({x}, {y}): the frozen picture changed");
    }
}

/// I1 micro-bench (ignored; `cargo test --release --lib -- --ignored --nocapture i1_bench`):
/// 2,000 item queries over a 2,000-item tree 12 deep, the old gsw-rs shape (`query_item` and a
/// 14-float Vec per call) against the walk alone and the scratch-row write.
#[test]
#[ignore]
fn i1_bench_two_thousand_queries() {

    use crate::state::*;
    let mut s = ResolvedState::empty(13);
    let canvas = Parent { kind: ParentKind::Canvas, id: 1 };
    let (n, depth) = (2000u32, 12u32);
    let mut roots = Vec::new();
    for id in 10..10 + n {
        let k = id - 10;
        let parent = if k % depth == 0 { canvas } else { in_item(id - 1) };
        let kids = if k % depth == depth - 1 || id == 9 + n { vec![] } else { vec![id + 1] };
        let mut it = item(id, parent, kids, Some([0.0, 0.0, 8.0, 8.0]));
        it.xform = [1.0, 0.01, -0.01, 1.0, 3.0, 2.0];
        if k % depth == 0 {
            roots.push(id);
        }
        s.items.insert(id, it);
    }
    s.canvases.insert(1, Canvas { id: 1, origin: Origin::RootQuery, root: true, attached: true,
        layer: 0, sublayer: 0, items: roots, xform: geom::IDENTITY, modulate: [1.0; 4] });
    let mut a = Applier::new(Viewport { width: 640, height: 360, clear: [0.0, 0.0, 0.0, 1.0],
        global_xform: geom::IDENTITY, cull_mask: 0xffff_ffff,
        format: gsw_canvas_draw_list::Format::Rgb10A2 });
    let delta = crate::state::TxDelta { full: true, canvases_upserted: vec![1],
        items_upserted: s.items.keys().copied().collect(),
        items_commands: s.items.keys().copied().collect(), ..Default::default() };
    a.apply(&s, &delta, &super::payloads::PayloadStore::default());
    let ids: Vec<u32> = (10..10 + n).collect();
    let time = |label: &str, f: &mut dyn FnMut() -> f64| {
        let mut best = f64::MAX;
        let mut sink = 0.0;
        for _ in 0..50 {
            let t = std::time::Instant::now();
            sink += f();
            best = best.min(t.elapsed().as_secs_f64() * 1e3);
        }
        println!("i1-bench {label}: {best:.4} ms per 2000 (sink {sink})");
    };
    time("query_item+vec", &mut || {
        let mut acc = 0.0;
        for &id in &ids {
            let f = a.query_item(&s, id).unwrap();
            let mut out: Vec<f64> = Vec::with_capacity(14);
            out.push(f.parent.map_or(-1.0, f64::from));
            out.push(f64::from(u8::from(f.visible)));
            out.push(f64::from(u8::from(f.xform.is_some())));
            out.extend(f.xform.unwrap_or([0.0; 6]).iter().map(|x| f64::from(*x)));
            out.push(f64::from(u8::from(f.rect.is_some())));
            out.extend(f.rect.unwrap_or([0.0; 4]).iter().map(|x| f64::from(*x)));
            acc += std::hint::black_box(out)[1];
        }
        acc
    });
    time("item_visible", &mut || {
        let mut acc = 0.0;
        for &id in &ids {
            acc += f64::from(u8::from(a.item_visible(&s, id).unwrap()));
        }
        acc
    });
    let mut row = [0.0f64; 14];
    time("query_item+row", &mut || {
        let mut acc = 0.0;
        for &id in &ids {
            let f = a.query_item(&s, id).unwrap();
            row[0] = f.parent.map_or(-1.0, f64::from);
            row[1] = f64::from(u8::from(f.visible));
            row[2] = f64::from(u8::from(f.xform.is_some()));
            for (o, x) in row[3..9].iter_mut().zip(f.xform.unwrap_or([0.0; 6])) {
                *o = f64::from(x);
            }
            row[9] = f64::from(u8::from(f.rect.is_some()));
            for (o, x) in row[10..14].iter_mut().zip(f.rect.unwrap_or([0.0; 4])) {
                *o = f64::from(x);
            }
            acc += std::hint::black_box(&row)[1];
        }
        acc
    });
}

#[test]
fn deferred_cover_settles_apply_and_redraw_dirt_before_consumption() {
    let s = base();
    let store = PayloadStore::default();
    let mut eager = applier();
    let mut deferred = applier();
    deferred.set_deferred_cover(true);
    for a in [&mut eager, &mut deferred] {
        a.apply(&s, &full_delta(&s), &store);
    }
    assert!(!eager.cover_due());
    assert!(deferred.cover_due());
    assert!(deferred.settle_cover());
    assert!(!deferred.settle_cover(), "a settled list does no more cover work");
    assert_eq!(format!("{:?}", eager.list), format!("{:?}", deferred.list));
    assert_eq!(eager.expected_calls(), deferred.expected_calls());
    for a in [&mut eager, &mut deferred] {
        a.list.consumed();
    }
    for (xf, visible) in [(LIFT, true), (geom::IDENTITY, false), (geom::IDENTITY, true)] {
        let (ids, vals) = table(P, xf, TINT, visible);
        for a in [&mut eager, &mut deferred] {
            a.set_overrides(&ids, &vals).unwrap();
            a.refresh_overrides(&s, &store);
        }
        assert!(deferred.cover_due(), "redraw refresh must schedule cover without apply");
        deferred.settle_cover();
        assert!(deferred.cover_recheck());
        assert_eq!(eager.paint_digest(), deferred.paint_digest());
        assert_eq!(eager.expected_calls(), deferred.expected_calls());
        assert_eq!(deferred.stats.emitted_draws, deferred.list.draws.len() as u32);
        for a in [&mut eager, &mut deferred] {
            a.list.consumed();
        }
    }
}

#[test]
fn deferred_cover_keeps_dirt_from_two_applies_and_refresh() {
    let mut s = base();
    let store = PayloadStore::default();
    let mut a = applier();
    a.set_deferred_cover(true);
    a.apply(&s, &full_delta(&s), &store);
    a.settle_cover();
    a.list.consumed();
    for id in [C1, Q] {
        s.items.get_mut(&id).unwrap().xform[4] += 3.0;
        a.apply(&s, &TxDelta { items_upserted: vec![id], ..TxDelta::default() }, &store);
    }
    let dirt = a.list.dirty.items.clone();
    assert!(!dirt.is_empty());
    let (ids, vals) = table(P, LIFT, TINT, true);
    a.set_overrides(&ids, &vals).unwrap();
    assert_eq!(a.refresh_overrides(&s, &store), Refresh::Moved);
    assert!(a.cover_due());
    assert!(
        dirt.as_slice().iter().all(|&(start, end)| a.list.dirty.items.as_slice().iter()
            .any(|&(lo, hi)| lo <= start && hi >= end)),
        "refresh lost apply dirt"
    );
    a.settle_cover();
    assert!(a.cover_recheck());
    let mut fresh = applier();
    fresh.set_overrides(&ids, &vals).unwrap();
    fresh.apply(&s, &full_delta(&s), &store);
    assert_eq!(a.paint_digest(), fresh.paint_digest());
}

#[test]
fn deferred_cover_restoration_schedules_and_disabling_settles() {
    let (s, store, hash) = tex_scene();
    let mut a = applier();
    a.set_deferred_cover(true);
    a.apply(&s, &full_delta_tex(&s), &store);
    a.settle_cover();
    a.list.consumed();
    a.context_restored(&store);
    assert!(a.cover_due());
    a.settle_cover();
    assert!(a.cover_recheck());
    a.restore_unavailable(hash);
    assert!(a.cover_due());
    a.set_deferred_cover(false);
    assert!(!a.cover_due());
    assert!(a.cover_recheck());
    a.apply(&s, &full_delta_tex(&s), &store);
    assert!(!a.cover_due(), "eager mode is restored");
}

#[test]
fn clip_outset_widens_screen_clip_and_both_pick_orders() {
    use super::overrides::PickOrder;
    let store = PayloadStore::default();
    let mut s = base();
    // Ancestor bounds x to [10, 135), y to [200, 300).
    let g = s.items.get_mut(&G).unwrap();
    g.commands.list.clear();
    g.clip = true;
    g.custom_rect = true;
    g.custom_rect_rect = [0.0, 0.0, 125.0, 100.0];
    let p = s.items.get_mut(&P).unwrap();
    p.clip = true;
    p.custom_rect = true;
    p.custom_rect_rect = [0.0, 0.0, 100.0, 50.0];
    p.children = vec![C1];
    let c = s.items.get_mut(&C1).unwrap();
    c.xform = geom::IDENTITY;
    c.children = vec![C2];
    c.commands.list.clear();
    let d = s.items.get_mut(&C2).unwrap();
    d.parent = Some(in_item(C1));
    d.commands.list = vec![Command::Rect {
        aa: false,
        rect: [-20.0, -20.0, 160.0, 100.0],
        color: [1.0; 4],
    }];
    s.items.remove(&Q);
    s.canvases.get_mut(&CANVAS).unwrap().items = vec![G];
    let mut b = applier();
    let mut vals = vec![
        1.2, 0.0, 0.0, 1.2, -3.0, -40.0, 1.0, 1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0,
    ];
    // Scale child about parent's top-left; parent clip stays [15, 200, 100, 50].
    b.set_overrides(&[C1], &vals).unwrap();
    b.apply(&s, &full_delta(&s), &store);
    b.set_hit_filters(&[C2], &[HIT_INPUT]).unwrap();
    let check = |b: &mut Applier, x, y, want| {
        assert_eq!(b.hit_test(x, y), want, "drawn hit at ({x}, {y})");
        for order in [PickOrder::Drawn, PickOrder::Tree] {
            b.set_pick_order(order);
            assert_eq!(b.pick(&s, x, y), want, "{order:?} at ({x}, {y})");
        }
    };
    check(&mut b, 110.0, 225.0, Some(C2));
    check(&mut b, 120.0, 225.0, None);
    check(&mut b, 12.0, 225.0, None);
    assert_eq!(b.list.draws[0].scissor, [15, 200, 100, 50]);
    vals.extend_from_slice(&[
        1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 1.0, 1.0, 1.0, 1.0, 0.0, 10.0, 0.0, 30.0, 0.0,
    ]);
    b.set_overrides(&[C1, P], &vals).unwrap();
    assert_eq!(b.refresh_overrides(&s, &store), Refresh::Walked);
    assert_eq!(b.list.draws[0].scissor, [10, 200, 125, 50]);
    check(&mut b, 120.0, 225.0, Some(C2));
    check(&mut b, 12.0, 225.0, Some(C2));
    check(&mut b, 136.0, 225.0, None); // ancestor still bounds right edge
    check(&mut b, 120.0, 251.0, None); // vertical edge remains cropped

    // An outset-only edit must recompute the scissor.
    vals[28..32].fill(0.0);
    b.set_overrides(&[C1, P], &vals).unwrap();
    assert_eq!(b.refresh_overrides(&s, &store), Refresh::Walked);
    check(&mut b, 120.0, 225.0, None);
    assert_eq!(b.list.draws[0].scissor, [15, 200, 100, 50]);
}

#[test]
fn clip_outset_uses_presentation_edges_and_revives_a_culled_clipper() {
    let store = PayloadStore::default();
    let mut s = base();
    // P's screen box is [30, 200, 20, 20]; local edges must not scale the outsets.
    let p = s.items.get_mut(&P).unwrap();
    p.clip = true;
    p.custom_rect = true;
    p.custom_rect_rect = [0.0, 0.0, 10.0, 10.0];
    p.xform = [2.0, 0.0, 0.0, 2.0, 20.0, 0.0];
    p.children = vec![C1];
    let c = s.items.get_mut(&C1).unwrap();
    c.xform = geom::IDENTITY;
    c.commands.list = vec![Command::Rect {
        aa: false,
        rect: [-100.0, -100.0, 300.0, 300.0],
        color: [1.0; 4],
    }];
    s.items.remove(&C2);
    s.items.remove(&Q);
    s.items.get_mut(&G).unwrap().commands.list.clear();
    s.canvases.get_mut(&CANVAS).unwrap().items = vec![G];
    let mut b = applier();
    b.apply(&s, &full_delta(&s), &store);
    let unchanged = b.paint_digest();
    let (ids, mut vals) = table(P, geom::IDENTITY, [1.0; 4], true);
    b.set_overrides(&ids, &vals).unwrap();
    b.refresh_overrides(&s, &store);
    assert_eq!(
        b.paint_digest(),
        unchanged,
        "zero outset changes no draw bits"
    );
    vals[12..].copy_from_slice(&[3.0, 5.0, 7.0, 11.0]);
    b.set_overrides(&ids, &vals).unwrap();
    assert_eq!(b.refresh_overrides(&s, &store), Refresh::Walked);
    assert_eq!(b.list.draws[0].scissor, [27, 195, 30, 36]);
    // The same values on a non-clipping child have no effect.
    let digest = b.paint_digest();
    let mut both = vals.clone();
    both.extend_from_slice(&vals);
    b.set_overrides(&[P, C1], &both).unwrap();
    b.refresh_overrides(&s, &store);
    assert_eq!(b.paint_digest(), digest);
    b.set_overrides(&[], &[]).unwrap();
    assert_eq!(b.refresh_overrides(&s, &store), Refresh::Walked);
    assert_eq!(b.paint_digest(), unchanged);
    // Clip has no intersection with viewport, so move_subtree would skip this unwalked item.
    s.items.get_mut(&P).unwrap().xform[4] = -50.0;
    b.apply(&s, &full_delta(&s), &store);
    assert!(b.list.draws.is_empty());
    vals[12..].copy_from_slice(&[0.0, 0.0, 50.0, 0.0]);
    b.set_overrides(&ids, &vals).unwrap();
    assert_eq!(b.refresh_overrides(&s, &store), Refresh::Walked);
    assert_eq!(b.list.draws[0].scissor, [0, 200, 30, 20]);
    assert_eq!(b.hit_test(10.0, 210.0), Some(C1));
    // A prepared transaction must consume an outset-only change too.
    let delta = TxDelta {
        seq: 2,
        ..TxDelta::default()
    };
    b.prepare(&s, &delta);
    vals[14] = 0.0;
    b.set_overrides(&ids, &vals).unwrap();
    assert_eq!(b.refresh_overrides(&s, &store), Refresh::Deferred);
    b.apply(&s, &delta, &store);
    assert!(b.list.draws.is_empty());
}

#[test]
fn viewport_resize_matches_fresh_applier_with_frozen_records() {
    let store = PayloadStore::default();
    for remove in [false, true] {
        let mut s = base();
        let mut a = applier();
        let mut vp = *a.viewport();
        vp.width /= 2;
        vp.height /= 2;
        vp.global_xform = [0.5, 0.0, 0.0, 0.5, 0.0, 0.0];
        let mut b = Applier::new(vp);
        // Freeze semantics themselves are out of scope: both appliers see the same history.
        for ap in [&mut a, &mut b] {
            ap.apply(&s, &full_delta(&s), &store);
            freeze(ap, &s, &store, &[P], 2);
        }
        let d = if remove {
            s.items.remove(&P);
            s.items.remove(&C1);
            s.items.remove(&C2);
            s.items.get_mut(&G).unwrap().children.clear();
            TxDelta {
                items_upserted: vec![G],
                items_removed: vec![P, C1, C2],
                ..TxDelta::default()
            }
        } else {
            let child = s.items.get_mut(&C1).unwrap();
            child.commands = Commands::default();
            child.content_version += 1;
            child.xform[4] += 40.0;
            TxDelta {
                items_upserted: vec![C1],
                items_commands: vec![C1],
                ..TxDelta::default()
            }
        };
        for ap in [&mut a, &mut b] {
            ap.apply(&s, &d, &store);
            ap.list.consumed();
        }
        let held_ids = |ap: &Applier| -> std::collections::BTreeSet<Id> {
            ap.frozen
                .keys()
                .copied()
                .filter(|id| ap.items.contains_key(id))
                .collect()
        };
        let before = held_ids(&a);
        assert!(!before.is_empty());
        a.set_viewport(vp);
        assert!(a.reapply(&s, &store));
        assert_eq!(
            held_ids(&a),
            before,
            "held records changed, removed={remove}"
        );
        assert_eq!(a.paint_digest(), b.paint_digest(), "removed={remove}");
    }
}
