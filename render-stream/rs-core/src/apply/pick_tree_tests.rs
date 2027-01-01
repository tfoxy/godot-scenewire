//! `Applier::pick_tree`,
//! Godot 4.5.1's GUI pick order (`Viewport::gui_find_control`), over hand-built states. Each test
//! names the Godot rule it reproduces; the sabotages must each change an answer.

use super::overrides::{OverrideSabotage, PickOrder, HIT_IGNORE, HIT_INPUT, OVERRIDE_FLOATS};
use super::*;
use crate::state::*;

const CANVAS: Id = 1;
const OVER: Id = 2;
const UNDER: Id = 3;

fn at(x: f32, y: f32) -> Xform {
    [1.0, 0.0, 0.0, 1.0, x, y]
}

/// An item at `xform` under `parent`, drawing `draw` (a rect in its own space) if any, with a
/// custom rect (a Control's `Rect2(0, size)`) if `size` is set.
fn node(
    id: Id,
    parent: Parent,
    draw_index: i64,
    xform: Xform,
    draw: Option<[f32; 4]>,
    size: Option<[f32; 2]>,
) -> Item {
    Item {
        id,
        origin: Origin::Created,
        parent: Some(parent),
        children: Vec::new(),
        visible: true,
        draw_index,
        z_index: 0,
        z_relative: true,
        behind: false,
        clip: false,
        custom_rect: size.is_some(),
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
        xform,
        modulate: [1.0; 4],
        self_modulate: [1.0; 4],
        custom_rect_rect: size.map_or([0.0; 4], |[w, h]| [0.0, 0.0, w, h]),
        commands: Commands {
            list: draw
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

fn in_item(id: Id) -> Parent {
    Parent {
        kind: ParentKind::Item,
        id,
    }
}

fn in_canvas(id: Id) -> Parent {
    Parent {
        kind: ParentKind::Canvas,
        id,
    }
}

/// A Control: drawn over its whole rect when `drawn`, else drawing nothing.
fn control(
    id: Id,
    parent: Parent,
    draw_index: i64,
    xform: Xform,
    size: [f32; 2],
    drawn: bool,
) -> Item {
    let draw = drawn.then_some([0.0, 0.0, size[0], size[1]]);
    node(id, parent, draw_index, xform, draw, Some(size))
}

/// A state from items; every parent's `children` and every canvas's `items` are filled in the
/// order given. Canvases: `CANVAS` (layer 0) always, `OVER` (layer 1) and `UNDER` (layer -1) when
/// an item names them.
fn state(items: Vec<Item>) -> ResolvedState {
    let mut s = ResolvedState::empty(13);
    for (cid, layer) in [(CANVAS, 0), (OVER, 1), (UNDER, -1)] {
        let roots: Vec<Id> = items
            .iter()
            .filter(|it| it.parent == Some(in_canvas(cid)))
            .map(|it| it.id)
            .collect();
        if cid != CANVAS && roots.is_empty() {
            continue;
        }
        s.canvases.insert(
            cid,
            Canvas {
                id: cid,
                origin: Origin::RootQuery,
                root: cid == CANVAS,
                attached: true,
                layer,
                sublayer: 0,
                items: roots,
                xform: geom::IDENTITY,
                modulate: [1.0; 4],
            },
        );
    }
    let ids: Vec<(Id, Option<Parent>)> = items.iter().map(|it| (it.id, it.parent)).collect();
    for it in items {
        s.items.insert(it.id, it);
    }
    for (id, parent) in ids {
        if let Some(p) = parent.filter(|p| p.kind == ParentKind::Item) {
            s.items.get_mut(&p.id).unwrap().children.push(id);
        }
    }
    s
}

fn full_delta(s: &ResolvedState) -> TxDelta {
    TxDelta {
        full: true,
        canvases_upserted: s.canvases.keys().copied().collect(),
        items_upserted: s.items.keys().copied().collect(),
        items_commands: s.items.keys().copied().collect(),
        ..TxDelta::default()
    }
}

fn applier() -> Applier {
    Applier::new(Viewport {
        width: 640,
        height: 360,
        clear: [0.0, 0.0, 0.0, 1.0],
        global_xform: geom::IDENTITY,
        cull_mask: 0xffff_ffff,
        format: Format::Rgb10A2,
    })
}

/// An applier that applied `s`, with `filters` stated and `order` chosen.
fn applied(s: &ResolvedState, filters: &[(Id, u8)], order: Option<PickOrder>) -> Applier {
    applied_with(s, filters, order, OverrideSabotage::default())
}

fn applied_with(
    s: &ResolvedState,
    filters: &[(Id, u8)],
    order: Option<PickOrder>,
    sabotage: OverrideSabotage,
) -> Applier {
    let mut b = applier();
    b.ov_sabotage = sabotage;
    let (ids, fs): (Vec<u32>, Vec<u8>) = filters.iter().copied().unzip();
    b.set_hit_filters(&ids, &fs).unwrap();
    if let Some(o) = order {
        b.set_pick_order(o);
    }
    b.apply(s, &full_delta(s), &PayloadStore::default());
    b
}

const STOP: u8 = HIT_INPUT;
const IGN: u8 = HIT_IGNORE;

// ---------------------------------------------------------------- the STS2 hand card (`Hitbox`)

/// STS2's hand card: `Card` (an IGNORE Control) holds drawn items with no node (no filter: the
/// card's art, made straight through the RenderingServer) and, last, `Hitbox`, a STOP Control
/// that draws nothing. Behind it all a full-screen PASS `Back`.
const BACK: Id = 10;
const CARD: Id = 11;
const ART: Id = 12;
const GLOW: Id = 13;
const HITBOX: Id = 14;

fn hand_card() -> (ResolvedState, Vec<(Id, u8)>) {
    let s = state(vec![
        control(
            BACK,
            in_canvas(CANVAS),
            0,
            geom::IDENTITY,
            [640.0, 360.0],
            true,
        ),
        control(
            CARD,
            in_canvas(CANVAS),
            1,
            at(100.0, 100.0),
            [120.0, 160.0],
            false,
        ),
        node(
            ART,
            in_item(CARD),
            0,
            geom::IDENTITY,
            Some([0.0, 0.0, 120.0, 160.0]),
            None,
        ),
        node(
            GLOW,
            in_item(CARD),
            0,
            geom::IDENTITY,
            Some([-10.0, -10.0, 140.0, 180.0]),
            None,
        ),
        control(
            HITBOX,
            in_item(CARD),
            0,
            at(10.0, 10.0),
            [100.0, 140.0],
            false,
        ),
    ]);
    // Couch's statements: role widgets STOP, every other node IGNORE, items with no node unstated.
    let filters = vec![(BACK, STOP), (CARD, IGN), (HITBOX, STOP)];
    (s, filters)
}

#[test]
fn an_undrawn_hitbox_over_drawn_nodeless_items_is_found() {
    // Godot: Hitbox (the card's last child, STOP, rect 110..210 x 110..250) answers first; the
    // no-node items are no Controls; Card is IGNORE; outside the Hitbox, Back.
    let (s, f) = hand_card();
    let tree = applied(&s, &f, Some(PickOrder::Tree));
    assert_eq!(tree.pick(&s, 150.0, 180.0), Some(HITBOX));
    assert_eq!(
        tree.pick(&s, 105.0, 105.0),
        Some(BACK),
        "on the art, outside the hitbox"
    );
    assert_eq!(tree.pick(&s, 400.0, 300.0), Some(BACK));
    // HIT1's draw order answers the drawn art (no filter: "counts as drawn").
    let drawn = applied(&s, &f, None);
    assert_eq!(drawn.pick(&s, 150.0, 180.0), Some(GLOW));
    // `pick-no-rect`: the drawn content rect only; Hitbox draws nothing, so it is never found.
    let no_rect = applied_with(
        &s,
        &f,
        Some(PickOrder::Tree),
        OverrideSabotage {
            pick_no_rect: true,
            ..Default::default()
        },
    );
    assert_eq!(
        no_rect.pick(&s, 150.0, 180.0),
        Some(BACK),
        "pick-no-rect not caught"
    );
}

// ------------------------------------------------------------------ z_index and show_behind_parent

const ZHIGH: Id = 20;
const ZLOW: Id = 21;
const BPARENT: Id = 22;
const BCHILD: Id = 23;

fn z_and_behind() -> (ResolvedState, Vec<(Id, u8)>) {
    let mut zhigh = control(
        ZHIGH,
        in_canvas(CANVAS),
        0,
        at(0.0, 0.0),
        [80.0, 80.0],
        true,
    );
    zhigh.z_index = 5;
    let zlow = control(
        ZLOW,
        in_canvas(CANVAS),
        1,
        at(40.0, 0.0),
        [80.0, 80.0],
        true,
    );
    let bparent = control(
        BPARENT,
        in_canvas(CANVAS),
        2,
        at(200.0, 0.0),
        [100.0, 80.0],
        true,
    );
    let mut bchild = control(
        BCHILD,
        in_item(BPARENT),
        0,
        at(20.0, 20.0),
        [60.0, 40.0],
        true,
    );
    bchild.behind = true;
    let s = state(vec![zhigh, zlow, bparent, bchild]);
    let f = vec![(ZHIGH, STOP), (ZLOW, STOP), (BPARENT, STOP), (BCHILD, STOP)];
    (s, f)
}

#[test]
fn z_index_and_show_behind_parent_do_not_change_the_pick() {
    // Godot ignores z_index (the later sibling ZLow answers where they overlap, though ZHigh is
    // drawn over it) and show_behind_parent (children before their parent: BChild, though drawn
    // under BParent).
    let (s, f) = z_and_behind();
    let tree = applied(&s, &f, Some(PickOrder::Tree));
    assert_eq!(tree.pick(&s, 60.0, 40.0), Some(ZLOW));
    assert_eq!(tree.pick(&s, 20.0, 40.0), Some(ZHIGH));
    assert_eq!(tree.pick(&s, 250.0, 40.0), Some(BCHILD));
    assert_eq!(tree.pick(&s, 205.0, 5.0), Some(BPARENT));
    let drawn = applied(&s, &f, None);
    assert_eq!(drawn.pick(&s, 60.0, 40.0), Some(ZHIGH));
    assert_eq!(drawn.pick(&s, 250.0, 40.0), Some(BPARENT));
    // `pick-draw-order`: HIT1's reading under "tree".
    let sab = applied_with(
        &s,
        &f,
        Some(PickOrder::Tree),
        OverrideSabotage {
            pick_draw_order: true,
            ..Default::default()
        },
    );
    assert_eq!(
        sab.pick(&s, 60.0, 40.0),
        Some(ZHIGH),
        "pick-draw-order not caught (z)"
    );
    assert_eq!(
        sab.pick(&s, 250.0, 40.0),
        Some(BPARENT),
        "pick-draw-order not caught (behind)"
    );
}

#[test]
fn draw_index_ties_put_the_later_sibling_first() {
    // A tie keeps the state's (append) order, the later item on top: the walk draws it last, and
    // the pick tries it first.
    let a = control(30, in_canvas(CANVAS), 4, geom::IDENTITY, [50.0, 50.0], true);
    let b = control(31, in_canvas(CANVAS), 4, geom::IDENTITY, [50.0, 50.0], true);
    let s = state(vec![a, b]);
    let f = [(30, STOP), (31, STOP)];
    assert_eq!(
        applied(&s, &f, Some(PickOrder::Tree)).pick(&s, 10.0, 10.0),
        Some(31)
    );
    assert_eq!(applied(&s, &f, None).pick(&s, 10.0, 10.0), Some(31));
}

// --------------------------------------------------------------------- IGNORE overlays and decor

#[test]
fn ignore_overlays_and_decoration_are_passed_through() {
    // A full-screen IGNORE overlay (drawn last, a transparent shader rect) and a Node2D decor
    // item with no filter (drawn over the button) are never the answer; the button is.
    const BUTTON: Id = 40;
    const DECOR: Id = 41;
    const VEIL: Id = 42;
    let s = state(vec![
        control(
            BUTTON,
            in_canvas(CANVAS),
            0,
            at(100.0, 100.0),
            [80.0, 30.0],
            true,
        ),
        node(
            DECOR,
            in_canvas(CANVAS),
            1,
            at(90.0, 90.0),
            Some([0.0, 0.0, 60.0, 60.0]),
            None,
        ),
        control(
            VEIL,
            in_canvas(CANVAS),
            2,
            geom::IDENTITY,
            [640.0, 360.0],
            true,
        ),
    ]);
    let f = [(BUTTON, STOP), (VEIL, IGN)];
    let tree = applied(&s, &f, Some(PickOrder::Tree));
    assert_eq!(tree.pick(&s, 120.0, 110.0), Some(BUTTON));
    assert_eq!(
        tree.pick(&s, 95.0, 95.0),
        None,
        "decor and veil only: nothing takes input"
    );
    // HIT1 answers the unstated decor (counts as drawn).
    assert_eq!(applied(&s, &f, None).pick(&s, 120.0, 110.0), Some(DECOR));
}

// ---------------------------------------------------------------------------------- clip_contents

#[test]
fn a_clipping_control_prunes_its_children_outside_its_rect() {
    const CLIP: Id = 50;
    const KID: Id = 51;
    const BEHIND: Id = 52;
    let mut clip = control(
        CLIP,
        in_canvas(CANVAS),
        1,
        at(100.0, 100.0),
        [80.0, 80.0],
        true,
    );
    clip.clip = true;
    let s = state(vec![
        control(
            BEHIND,
            in_canvas(CANVAS),
            0,
            at(100.0, 100.0),
            [200.0, 80.0],
            true,
        ),
        clip,
        control(KID, in_item(CLIP), 0, at(60.0, 0.0), [80.0, 40.0], true),
    ]);
    let f = [(CLIP, IGN), (KID, STOP), (BEHIND, STOP)];
    let tree = applied(&s, &f, Some(PickOrder::Tree));
    assert_eq!(tree.pick(&s, 170.0, 110.0), Some(KID), "inside the clip");
    assert_eq!(
        tree.pick(&s, 220.0, 110.0),
        Some(BEHIND),
        "outside the clip"
    );
    // An IGNORE clipping Control still clips (Godot tests `has_point` before any filter).
    let sab = applied_with(
        &s,
        &f,
        Some(PickOrder::Tree),
        OverrideSabotage {
            pick_no_clip: true,
            ..Default::default()
        },
    );
    assert_eq!(
        sab.pick(&s, 220.0, 110.0),
        Some(KID),
        "pick-no-clip not caught"
    );
}

// ------------------------------------------------------------------- canvas layers and top level

#[test]
fn canvas_layers_order_the_roots_top_first() {
    // CanvasLayer 1 is tried before the viewport's canvas, CanvasLayer -1 after it.
    let s = state(vec![
        control(
            60,
            in_canvas(CANVAS),
            0,
            at(100.0, 0.0),
            [100.0, 100.0],
            true,
        ),
        control(61, in_canvas(OVER), 0, at(150.0, 0.0), [100.0, 100.0], true),
        control(62, in_canvas(UNDER), 0, at(50.0, 0.0), [250.0, 100.0], true),
    ]);
    let f = [(60, STOP), (61, STOP), (62, STOP)];
    let tree = applied(&s, &f, Some(PickOrder::Tree));
    assert_eq!(tree.pick(&s, 170.0, 50.0), Some(61));
    assert_eq!(tree.pick(&s, 120.0, 50.0), Some(60));
    assert_eq!(tree.pick(&s, 60.0, 50.0), Some(62));
    assert_eq!(tree.pick(&s, 280.0, 50.0), Some(62));
    assert_eq!(tree.pick(&s, 320.0, 50.0), None);
}

#[test]
fn a_top_level_control_is_a_canvas_root_raised_after_its_parent() {
    // A `top_level` Control's RS parent is the canvas and its draw index is raised after the
    // root it sits in, so it is tried before that root's whole subtree, as Godot tries it (a
    // GUI root later in tree order than the root holding it).
    const ROOT: Id = 70;
    const LATE: Id = 71;
    const TOP: Id = 72;
    let s = state(vec![
        control(
            ROOT,
            in_canvas(CANVAS),
            0,
            geom::IDENTITY,
            [640.0, 360.0],
            false,
        ),
        control(
            LATE,
            in_item(ROOT),
            5,
            at(100.0, 100.0),
            [100.0, 100.0],
            true,
        ),
        control(
            TOP,
            in_canvas(CANVAS),
            1,
            at(150.0, 150.0),
            [100.0, 100.0],
            true,
        ),
    ]);
    let f = [(ROOT, IGN), (LATE, STOP), (TOP, STOP)];
    assert_eq!(
        applied(&s, &f, Some(PickOrder::Tree)).pick(&s, 170.0, 170.0),
        Some(TOP)
    );
}

// -------------------------------------------------------------- visibility, transforms, modulate

#[test]
fn hidden_and_singular_items_prune_their_subtrees() {
    const UNDER_IT: Id = 80;
    const HIDDEN: Id = 81;
    const HKID: Id = 82;
    const FLAT: Id = 83;
    const FKID: Id = 84;
    let mut hidden = control(
        HIDDEN,
        in_canvas(CANVAS),
        1,
        at(0.0, 0.0),
        [100.0, 100.0],
        true,
    );
    hidden.visible = false;
    let flat = control(
        FLAT,
        in_canvas(CANVAS),
        2,
        [1.0, 0.0, 0.0, 0.0, 200.0, 0.0],
        [100.0, 100.0],
        true,
    );
    let s = state(vec![
        control(
            UNDER_IT,
            in_canvas(CANVAS),
            0,
            geom::IDENTITY,
            [400.0, 100.0],
            true,
        ),
        hidden,
        control(
            HKID,
            in_item(HIDDEN),
            0,
            geom::IDENTITY,
            [100.0, 100.0],
            true,
        ),
        flat,
        control(FKID, in_item(FLAT), 0, geom::IDENTITY, [100.0, 100.0], true),
    ]);
    let f = [
        (UNDER_IT, STOP),
        (HIDDEN, STOP),
        (HKID, STOP),
        (FLAT, STOP),
        (FKID, STOP),
    ];
    let tree = applied(&s, &f, Some(PickOrder::Tree));
    assert_eq!(
        tree.pick(&s, 50.0, 50.0),
        Some(UNDER_IT),
        "hidden prunes its visible child"
    );
    assert_eq!(
        tree.pick(&s, 250.0, 0.0),
        Some(UNDER_IT),
        "a singular transform prunes"
    );
}

#[test]
fn a_rotated_control_is_tested_in_its_own_space() {
    // 45 degrees about its origin at (200, 100): the AABB's corner (200 - 60, 110) is outside.
    let c = std::f32::consts::FRAC_1_SQRT_2;
    let rot = control(
        90,
        in_canvas(CANVAS),
        1,
        [c, c, -c, c, 200.0, 100.0],
        [80.0, 80.0],
        true,
    );
    let s = state(vec![
        control(
            91,
            in_canvas(CANVAS),
            0,
            geom::IDENTITY,
            [640.0, 360.0],
            false,
        ),
        rot,
    ]);
    let f = [(90, STOP), (91, STOP)];
    let tree = applied(&s, &f, Some(PickOrder::Tree));
    assert_eq!(tree.pick(&s, 200.0, 150.0), Some(90));
    assert_eq!(tree.pick(&s, 145.0, 110.0), Some(91));
}

#[test]
fn a_transparent_control_is_still_picked() {
    // Godot's picking ignores modulate: a Control at alpha 0 (which the walk culls) answers.
    let mut ghost = control(
        100,
        in_canvas(CANVAS),
        1,
        at(10.0, 10.0),
        [50.0, 50.0],
        true,
    );
    ghost.modulate = [1.0, 1.0, 1.0, 0.0];
    let s = state(vec![
        control(
            101,
            in_canvas(CANVAS),
            0,
            geom::IDENTITY,
            [100.0, 100.0],
            true,
        ),
        ghost,
    ]);
    let f = [(100, STOP), (101, STOP)];
    assert_eq!(
        applied(&s, &f, Some(PickOrder::Tree)).pick(&s, 30.0, 30.0),
        Some(100)
    );
    assert_eq!(applied(&s, &f, None).pick(&s, 30.0, 30.0), Some(101));
}

#[test]
fn overrides_move_and_hide_the_tree_pick_as_drawn() {
    // TAG2: an override moves Card by (200, 0): the Hitbox is found where it is drawn, and the
    // inverse maps the point back to the game's spot. A hidden override prunes the subtree.
    let (s, f) = hand_card();
    let mut b = applied(&s, &f, Some(PickOrder::Tree));
    let mut vals = Vec::with_capacity(OVERRIDE_FLOATS);
    vals.extend_from_slice(&[1.0, 0.0, 0.0, 1.0, 200.0, 0.0]);
    vals.extend_from_slice(&[1.0; 4]);
    vals.extend_from_slice(&[1.0, 0.0]);
    vals.extend_from_slice(&[0.0; 4]);
    b.set_overrides(&[CARD], &vals).unwrap();
    b.refresh_overrides(&s, &PayloadStore::default());
    assert_eq!(b.pick(&s, 350.0, 180.0), Some(HITBOX));
    assert_eq!(b.pick(&s, 150.0, 180.0), Some(BACK));
    assert_eq!(
        b.to_game(&s, 350.0, 180.0),
        Some((Some(HITBOX), [150.0, 180.0]))
    );
    vals[10] = 0.0;
    b.set_overrides(&[CARD], &vals).unwrap();
    b.refresh_overrides(&s, &PayloadStore::default());
    assert_eq!(b.pick(&s, 350.0, 180.0), Some(BACK));
}

// ------------------------------------------------------------------- ID-D8: no flip by default

#[test]
fn the_default_order_is_hit1s_reading_everywhere() {
    // Without `set_pick_order` every point answers what `Drawn` does, which is HIT1's code; and
    // `Tree` with no filters is the bare hit test (no item is known to take input).
    let (s, f) = z_and_behind();
    let default = applied(&s, &f, None);
    let drawn = applied(&s, &f, Some(PickOrder::Drawn));
    let tree = applied(&s, &f, Some(PickOrder::Tree));
    let mut differs = 0;
    for gy in 0..16 {
        for gx in 0..24 {
            let (x, y) = (gx as f32 * 13.0 + 6.5, gy as f32 * 6.0 + 3.0);
            assert_eq!(default.pick(&s, x, y), drawn.pick(&s, x, y), "({x}, {y})");
            differs += usize::from(default.pick(&s, x, y) != tree.pick(&s, x, y));
        }
    }
    assert!(
        differs > 0,
        "the grid must reach a point where the orders differ"
    );
    let bare = applied(&s, &[], Some(PickOrder::Tree));
    assert_eq!(bare.pick(&s, 60.0, 40.0), bare.hit_test(60.0, 40.0));
    assert_eq!(bare.pick(&s, 60.0, 40.0), Some(ZHIGH));
    assert_eq!(default.pick_order(), PickOrder::Drawn);
}

#[test]
fn the_order_survives_a_coding_resync() {
    let (s, f) = z_and_behind();
    let mut old = applied(&s, &f, Some(PickOrder::Tree));
    let mut fresh = applier();
    fresh.inherit_overrides(&mut old);
    fresh.apply(&s, &full_delta(&s), &PayloadStore::default());
    assert_eq!(fresh.pick_order(), PickOrder::Tree);
    assert_eq!(fresh.pick(&s, 60.0, 40.0), Some(ZLOW));
    assert!(PickOrder::from_code(2).is_err());
    assert_eq!(PickOrder::from_code(1), Ok(PickOrder::Tree));
}

#[test]
fn movement_uses_the_drawn_presentation_for_every_host_window() {
    use crate::item_meta::{ItemMetaCol, ItemMetaGrant, ItemMetaRow, ItemMetaTable};
    use crate::validate::{Options, Validator};
    use serde_json::json;

    let fixture = include_bytes!("../../../protocol/golden-24/draw-full.rs24");
    let record = crate::wire::split_records(fixture, 24).unwrap()[0];
    let validator = Validator::new(record.bytes(fixture), record.offset, Options::new(24)).unwrap();
    let mut session = validator.session().clone();
    session.viewport.stretch.mode = "canvas_items";
    session.viewport.root_size_policy = "presentation";
    let mut scene = state(vec![control(
        1,
        in_canvas(CANVAS),
        0,
        at(520., 800.),
        [80., 120.],
        true,
    )]);
    scene.frame = 7;
    // The canvas's own transform is always part of the picture.
    scene.canvases.get_mut(&CANVAS).unwrap().xform = at(20., 40.);
    let mut meta = ItemMetaTable {
        grant: Some(ItemMetaGrant {
            fields: vec!["instance_id".into(), "mouse_filter".into()],
            ..Default::default()
        }),
        ..Default::default()
    };
    meta.rows.insert(
        1,
        ItemMetaRow::Node(Box::new([
            ItemMetaCol::Str("1".into()),
            ItemMetaCol::Uint(0),
        ])),
    );
    let ids = json!(["1"]);
    let half = [0.5, 0., 0., 0.5, 0., 30.];
    // Godot rounds each axis of the window's content target to whole pixels.
    for (width, window, final_xform, presentation, factor) in [
        (
            2520,
            [1920, 1080],
            [1920. / 2520., 0., 0., 822. / 1080., 0., 129.],
            [2520, 1080],
            geom::IDENTITY,
        ),
        (
            2340,
            [1920, 1080],
            [1920. / 2340., 0., 0., 886. / 1080., 0., 97.],
            [2340, 1080],
            geom::IDENTITY,
        ),
        (
            1920,
            [2560, 1440],
            [4. / 3., 0., 0., 4. / 3., 0., 0.],
            [1920, 1080],
            geom::IDENTITY,
        ),
        (
            1920,
            [1280, 720],
            [2. / 3., 0., 0., 2. / 3., 0., 0.],
            [1920, 1080],
            geom::IDENTITY,
        ),
        (
            1920,
            [1920, 1080],
            geom::IDENTITY,
            [1920, 1080],
            geom::IDENTITY,
        ),
        // Non-identity global canvas transform with no stretch.
        (
            1920,
            [1920, 1080],
            at(75., 25.),
            [1920, 1080],
            geom::IDENTITY,
        ),
        // In a scaled presentation the final transform, including its margin, is drawn.
        (1920, [960, 600], half, [960, 600], half),
    ] {
        session.viewport.logical_size = [width, 1080];
        session.viewport.presentation_size = Some(presentation);
        session.viewport.host_window_size = window;
        session.host_final_xform = final_xform;
        let mut m = movement::Movement::default();
        m.observe(&scene, &TxDelta::default(), &meta, None, &session);
        m.applied();
        m.capture_native_bounds(&scene, std::iter::empty(), false, |_| true);
        let pose = geom::mul(&factor, &at(540., 840.));
        assert_eq!(
            m.poses(&ids)[0]["pose"],
            json!(pose),
            "{width} in {window:?}"
        );
        assert_eq!(
            m.bounds(&ids)[0]["bounds"],
            json!(geom::xform_rect(&pose, &[0., 0., 80., 120.]))
        );
        let row = |host, drawn| {
            json!([{
                "root":"1", "instanceId":"1", "itemGeneration":1, "generation":1,
                "handle":"card", "flags":3, "raised":false, "order":1,
                "pose":host, "drawn":drawn, "bounds":[0,0,80,120]
            }])
        };
        let window_pose = geom::mul(&final_xform, &at(540., 840.));
        let [x, y] = geom::xform_point(&pose, [40., 60.]);
        if window_pose != pose {
            assert!(!m.replace(7, &row(window_pose, window_pose)));
            assert_eq!(m.pick(x, y), json!({}));
        }
        assert!(m.replace(7, &row(pose, pose)));
        assert_eq!(m.pick(x, y)["mapped"], json!([x, y]));
        let drawn = geom::mul(&at(100., -160.), &pose);
        assert!(m.replace(7, &row(pose, drawn)));
        let hit = m.pick(x + 100., y - 160.);
        assert_eq!(hit["handle"], "card");
        assert_eq!(hit["mapped"], json!([x, y]));
        assert_eq!(geom::mul(&m.override_of(1).unwrap().xform, &pose), drawn);
        let local = m.native().next().unwrap().1;
        assert_eq!(geom::mul(&geom::mul(&factor, &at(20., 40.)), &local), drawn);
    }
}

#[test]
fn retained_movement_replays_applied_pictures_and_coalesced_identity_breaks() {
    use crate::item_meta::{ItemMetaCol, ItemMetaGrant, ItemMetaRow, ItemMetaTable};
    use serde_json::{json, Value};
    let trace: Value =
        serde_json::from_str(include_str!("../../tests/data/movement-replay.json")).unwrap();
    let mut rows = trace["fixture"]["objects"].clone();
    let mut scene = state(vec![
        control(1, in_canvas(CANVAS), 0, at(20., 30.), [30., 40.], true),
        control(
            2,
            in_item(1),
            1,
            [0., 1., -1., 0., 60., -10.],
            [30., 40.],
            true,
        ),
    ]);
    scene.frame = 7;
    scene.seq = 1;
    let mut meta = ItemMetaTable {
        grant: Some(ItemMetaGrant {
            fields: vec!["instance_id".into(), "mouse_filter".into()],
            ..Default::default()
        }),
        ..Default::default()
    };
    let mut ids = vec![];
    for (i, row) in rows.as_array_mut().unwrap().iter_mut().enumerate() {
        let id = (i + 1) as u32;
        ids.push(row["instanceId"].clone());
        meta.rows.insert(
            id,
            ItemMetaRow::Node(Box::new([
                ItemMetaCol::Str(row["instanceId"].as_str().unwrap().into()),
                ItemMetaCol::Uint(0),
            ])),
        );
        row["root"] = json!(id.to_string());
        row["itemGeneration"] = json!(1);
    }
    let mut m = movement::Movement::default();
    let observe = |m: &mut movement::Movement, scene: &ResolvedState, meta: &ItemMetaTable| {
        m.observe_scene(
            scene,
            &TxDelta::default(),
            meta,
            None,
            geom::IDENTITY,
            [640., 360.],
            u32::MAX,
        );
    };
    observe(&mut m, &scene, &meta);
    assert_eq!(m.picture(), json!({}));
    m.applied();
    let ids = Value::Array(ids);
    let roots = m.roots(&ids);
    assert_eq!(roots[0]["instanceId"], "9007199254740993");
    assert!(roots[0].get("pose").is_none());
    let host = m.poses(&ids);
    assert_eq!(host[1]["pose"], json!([0., 1., -1., 0., 80., 20.]));
    assert_eq!(m.poses(&json!([ids[0], "missing"])), json!([host[0]]));
    assert_eq!(m.poses(&json!([ids[0], ids[0]])), json!([]));
    assert_eq!(m.poses(&json!(vec!["missing"; 65])), json!([]));
    assert_eq!(m.roots(&json!([ids[0], "missing"])), json!([roots[0]]));
    assert_eq!(m.roots(&json!([ids[0], ids[0]])), json!([]));
    let mut a = applied(&scene, &[(1, STOP), (2, STOP)], Some(PickOrder::Tree));
    let cases = trace["transforms"].as_array().unwrap();
    assert_eq!(cases.len(), 4);
    for case in cases {
        for row in rows.as_array_mut().unwrap() {
            let mut drawn = row["pose"].clone();
            drawn[5] = json!(drawn[5].as_i64().unwrap() + case["offset"][1].as_i64().unwrap());
            row["drawn"] = drawn;
            row["raised"] = json!(case["offset"][1] != 0);
        }
        assert!(m.replace(7, &rows));
        assert_eq!(
            m.poses(&ids),
            host,
            "a local redraw must not change host poses"
        );
        m.install(&mut a).unwrap();
        a.refresh_overrides(&scene, &PayloadStore::default());
        let x = case["drawn"][0].as_f64().unwrap() as f32;
        let y = case["drawn"][1].as_f64().unwrap() as f32;
        let hit = m.pick(x, y);
        assert_eq!(hit["handle"], case["pick"]);
        assert_eq!(
            a.pick_tree(&scene, x, y),
            Some(if case["pick"] == "b" { 2 } else { 1 })
        );
        for field in ["local", "mapped"] {
            for k in 0..2 {
                assert_eq!(hit[field][k].as_f64(), case[field][k].as_f64());
            }
        }
        let poses: Vec<_> = m.native().collect();
        assert_eq!(poses[1].1, scene.items[&2].xform);
        if case["offset"][1] == 0 {
            assert!(poses.iter().all(|row| row.2.is_none()));
        } else {
            assert!(poses[1].2.unwrap() > poses[0].2.unwrap());
        }
        assert_eq!(m.picture(), json!({"frame":7,"sequence":1}));
    }
    let mut bad = rows.clone();
    bad[0]["drawn"] = json!([0, 0, 0, 0, 0, 0]);
    assert!(!m.replace(7, &bad));
    assert!(!m.replace(8, &rows));
    assert_eq!(m.pick(45., 18.)["handle"], "b");
    // Reparent and restore between applies. The currently displayed picture must
    // still be selectable until apply, then the old generation must fail.
    let original = scene.items[&2].parent;
    scene.items.get_mut(&2).unwrap().parent = Some(in_canvas(CANVAS));
    observe(&mut m, &scene, &meta);
    assert_eq!(
        m.poses(&ids),
        host,
        "a pending transaction is not displayed"
    );
    scene.items.get_mut(&2).unwrap().parent = original;
    observe(&mut m, &scene, &meta);
    assert_eq!(m.roots(&ids), roots);
    m.applied();
    assert_ne!(
        m.roots(&ids)[1]["itemGeneration"],
        roots[1]["itemGeneration"]
    );
    assert!(!m.replace(7, &rows));
    assert_eq!(m.pick(45., 18.), json!({}));
    let stale = m.roots(&ids);
    let removed = scene.items.remove(&1).unwrap();
    observe(&mut m, &scene, &meta);
    scene.items.insert(1, removed);
    observe(&mut m, &scene, &meta);
    m.applied();
    assert_ne!(
        m.roots(&ids)[1]["itemGeneration"],
        stale[1]["itemGeneration"]
    );
    meta.rows.insert(2, meta.rows[&1].clone());
    observe(&mut m, &scene, &meta);
    m.applied();
    assert_eq!(m.roots(&ids), json!([]));
    m.invalidate();
    assert_eq!(m.picture(), json!({}));
    assert_eq!(m.poses(&ids), json!([]));
}

#[test]
fn movement_requires_visible_input_geometry_and_a_representable_order() {
    use crate::item_meta::{ItemMetaCol, ItemMetaGrant, ItemMetaRow, ItemMetaTable};
    use serde_json::json;
    let mut parent = node(
        1,
        in_canvas(CANVAS),
        0,
        geom::IDENTITY,
        Some([0., 0., 16., 14.]),
        None,
    );
    parent.clip = true;
    // A Control with disable_visibility_clip keeps its input box, while its
    // draw scissor comes from the actual content.
    parent.custom_rect_rect = [0., 0., 90., 90.];
    let mut root = control(2, in_item(1), 1, geom::IDENTITY, [12., 18.], false);
    root.custom_rect = false;
    let mut decoration = node(
        3,
        in_item(2),
        1,
        geom::IDENTITY,
        Some([0., 0., 12., 18.]),
        None,
    );
    decoration.z_relative = false;
    decoration.z_index = -50;
    let mut s = state(vec![
        parent,
        root,
        decoration,
        control(4, in_canvas(CANVAS), 2, geom::IDENTITY, [20., 20.], true),
        control(5, in_canvas(OVER), 0, geom::IDENTITY, [20., 20.], true),
    ]);
    s.frame = 1;
    let mut meta = ItemMetaTable {
        grant: Some(ItemMetaGrant {
            fields: vec!["instance_id".into(), "mouse_filter".into()],
            ..Default::default()
        }),
        ..Default::default()
    };
    for id in [2, 5] {
        meta.rows.insert(
            id,
            ItemMetaRow::Node(Box::new([
                ItemMetaCol::Str(id.to_string().into()),
                ItemMetaCol::Uint(0),
            ])),
        );
    }
    let mut m = movement::Movement::default();
    let apply_scene = |m: &mut movement::Movement, scene: &ResolvedState, meta: &ItemMetaTable| {
        m.observe_scene(
            scene,
            &TxDelta::default(),
            meta,
            None,
            geom::IDENTITY,
            [640., 360.],
            u32::MAX,
        );
        m.applied();
    };
    apply_scene(&mut m, &s, &meta);
    let row = json!({"root":"2","instanceId":"2","itemGeneration":1,"handle":"target","generation":1,
        "order":1,"flags":3,"bounds":[0,0,90,90],"pose":[1,0,0,1,0,0],"drawn":[1,0,0,1,0,0],"raised":true});
    let rows = json!([row]);
    assert!(m.replace(1, &rows));
    assert_eq!(m.pick(11., 13.)["handle"], "target");
    assert_eq!(
        m.pick(12., 13.),
        json!({}),
        "the grant cannot enlarge the root's hit box"
    );
    assert_eq!(
        m.pick(11., 14.),
        json!({}),
        "drawn content clips despite a larger input box"
    );
    let native: Vec<_> = m.native().collect();
    assert_eq!(native[0].2, Some(4096));
    assert_eq!(
        native[1].2,
        Some(4095),
        "absolute-z decoration stays below its raised root"
    );
    let mut a = applied(&s, &[(2, STOP)], Some(PickOrder::Tree));
    m.install(&mut a).unwrap();
    assert_eq!(a.movement_order[&3], 4095);
    let mut mismatch = rows.clone();
    mismatch[0]["pose"][4] = json!(1);
    assert!(!m.replace(1, &mismatch));
    mismatch[0]["pose"][4] = json!(0.001);
    assert!(m.replace(1, &mismatch));
    let mut other = row.clone();
    other["root"] = json!("5");
    other["instanceId"] = json!("5");
    other["handle"] = json!("other");
    assert!(
        !m.replace(1, &json!([row, other])),
        "canvas layers cannot be reordered"
    );
    assert!(m.replace(1, &rows));

    s.items.get_mut(&1).unwrap().modulate[3] = 0.05;
    s.items.get_mut(&2).unwrap().modulate[3] = 0.1;
    apply_scene(&mut m, &s, &meta);
    assert_eq!(
        m.pick(11., 13.),
        json!({}),
        "combined alpha is below the draw threshold"
    );
    s.items.get_mut(&2).unwrap().modulate[3] = 1.;
    s.items.get_mut(&2).unwrap().xform = at(3., 0.);
    apply_scene(&mut m, &s, &meta);
    assert_eq!(
        m.pick(11., 13.)["handle"],
        "target",
        "continuous reflow keeps its grant"
    );
    let response = m.request(r#"{"op":"poses","ids":["2"]}"#);
    let result: serde_json::Value = serde_json::from_str(&response).unwrap();
    assert_eq!(result[0]["pose"], json!(at(3., 0.)));
    m.clear();
    assert_eq!(
        m.poses(&json!(["2"])),
        result,
        "pose queries need no active grant"
    );
    let mut reflow = rows.clone();
    reflow[0]["pose"] = result[0]["pose"].clone();
    reflow[0]["drawn"] = result[0]["pose"].clone();
    assert!(m.replace(1, &reflow));
    s.items.get_mut(&2).unwrap().xform = geom::IDENTITY;
    s.items.get_mut(&4).unwrap().z_index = 4096;
    apply_scene(&mut m, &s, &meta);
    assert!(
        !m.replace(1, &rows),
        "there is no z value above the competing sibling"
    );
    assert!(m.native().next().is_none());
    s.items.get_mut(&4).unwrap().z_index = 0;
    // An inputless visual root can be picked through its input descendant.
    let mut input = meta.rows.remove(&2).unwrap();
    if let ItemMetaRow::Node(ref mut columns) = input {
        columns[1] = ItemMetaCol::Uint(2);
    }
    meta.rows.insert(2, input);
    meta.rows.insert(
        3,
        ItemMetaRow::Node(Box::new([ItemMetaCol::Null, ItemMetaCol::Uint(0)])),
    );
    apply_scene(&mut m, &s, &meta);
    assert!(m.replace(1, &rows));
    assert_eq!(m.pick(11., 13.)["handle"], "target");
    assert_eq!(
        m.pick(12., 13.),
        json!({}),
        "descendant uses its drawn rectangle"
    );
}

#[test]
fn movement_ordinary_grants_keep_host_stacking_and_pick_order() {
    use crate::item_meta::{ItemMetaCol, ItemMetaGrant, ItemMetaRow, ItemMetaTable};
    use serde_json::json;
    let mut meta = ItemMetaTable {
        grant: Some(ItemMetaGrant {
            fields: vec!["instance_id".into(), "mouse_filter".into()],
            ..Default::default()
        }),
        ..Default::default()
    };
    let mut rows = vec![];
    for id in [1u32, 2] {
        meta.rows.insert(
            id,
            ItemMetaRow::Node(Box::new([
                ItemMetaCol::Str(id.to_string().into()),
                ItemMetaCol::Uint(0),
            ])),
        );
        rows.push(
            json!({"root":id.to_string(),"instanceId":id.to_string(),"itemGeneration":1,
            "handle":id.to_string(),"generation":1,"order":3-id,"flags":3,"bounds":[0,0,30,30],
            "pose":geom::IDENTITY,"drawn":geom::IDENTITY,"raised":false}),
        );
    }
    let mut container = control(10, in_canvas(CANVAS), 0, geom::IDENTITY, [30., 30.], false);
    container.z_index = 10;
    let child = control(1, in_item(10), 0, geom::IDENTITY, [30., 30.], true);
    let mut sibling = control(2, in_canvas(CANVAS), 1, geom::IDENTITY, [30., 30.], true);
    sibling.z_index = 5;
    let mut s = state(vec![container, child, sibling]);
    s.frame = 1;
    let mut m = movement::Movement::default();
    let observe = |m: &mut movement::Movement, s: &ResolvedState| {
        m.observe_scene(
            s,
            &TxDelta::default(),
            &meta,
            None,
            geom::IDENTITY,
            [640., 360.],
            u32::MAX,
        );
        m.applied();
    };
    observe(&mut m, &s);
    assert!(m.replace(1, &json!(rows)));
    let mut a = applied(&s, &[], None);
    m.install(&mut a).unwrap();
    a.refresh_overrides(&s, &PayloadStore::default());
    assert!(a.movement_order.is_empty());
    assert!(m.native().all(|(_, _, z, _)| z.is_none()));
    assert_eq!(a.hit_test(1., 1.), Some(1));
    assert_eq!(
        m.pick(1., 1.)["handle"],
        "1",
        "inherited z 10 is above sibling z 5"
    );
    s.items.get_mut(&10).unwrap().z_index = 0;
    s.seq += 1;
    m.observe_scene(
        &s,
        &TxDelta {
            seq: s.seq,
            items_upserted: vec![10],
            ..Default::default()
        },
        &meta,
        Some(&[]),
        geom::IDENTITY,
        [640., 360.],
        u32::MAX,
    );
    m.applied();
    assert_eq!(
        m.pick(1., 1.)["handle"],
        "2",
        "next picture updates effective host z"
    );

    let first = control(1, in_canvas(CANVAS), 0, geom::IDENTITY, [30., 30.], true);
    let second = control(2, in_canvas(CANVAS), 1, geom::IDENTITY, [30., 30.], true);
    let overlay = control(3, in_canvas(CANVAS), 2, at(15., 0.), [15., 30.], true);
    let mut s = state(vec![second, first, overlay]);
    s.frame = 1;
    let mut m = movement::Movement::default();
    observe(&mut m, &s);
    assert!(m.replace(1, &json!(rows)));
    let mut a = applied(&s, &[], None);
    m.install(&mut a).unwrap();
    a.refresh_overrides(&s, &PayloadStore::default());
    assert_eq!(a.hit_test(1., 1.), Some(2));
    assert_eq!(
        m.pick(1., 1.)["handle"],
        "2",
        "host draw order takes priority over grant order"
    );
    assert_eq!(
        a.hit_test(16., 1.),
        Some(3),
        "later ordinary overlay remains on top"
    );
    rows[0]["raised"] = json!(true);
    assert!(m.replace(1, &json!(rows)));
    m.install(&mut a).unwrap();
    a.refresh_overrides(&s, &PayloadStore::default());
    assert_eq!(a.movement_order.len(), 1);
    assert_eq!(a.hit_test(16., 1.), Some(1));
    assert_eq!(m.pick(16., 1.)["handle"], "1");
    rows[0]["raised"] = json!(false);
    assert!(m.replace(1, &json!(rows)));
    m.install(&mut a).unwrap();
    a.refresh_overrides(&s, &PayloadStore::default());
    assert!(a.movement_order.is_empty());
    assert_eq!(a.hit_test(16., 1.), Some(3));
}

#[test]
fn movement_bounds_follow_applied_commands_even_under_a_hidden_root() {
    use crate::item_meta::{ItemMetaCol, ItemMetaGrant, ItemMetaRow, ItemMetaTable};
    use serde_json::json;
    let mut root = control(1, in_canvas(CANVAS), 0, at(20., 30.), [500., 500.], false);
    root.visible = false;
    let mut child = node(
        2,
        in_item(1),
        0,
        [0., 1., -1., 0., 60., -10.],
        None,
        Some([900., 900.]),
    );
    child.commands.list.push(Command::TextureRect {
        tex: None,
        tile: false,
        transpose: true,
        rect: [0., 0., -40., 30.],
        modulate: [0.; 4],
    });
    // The query follows visible descendants, independent of the picker's cull mask.
    child.visibility_layer = 2;
    let mut decoration = control(3, in_item(2), 0, at(100., 10.), [5., 5.], true);
    decoration.use_identity_transform = true;
    let mut hidden = control(4, in_item(1), 1, at(900., 900.), [20., 20.], true);
    hidden.visible = false;
    hidden.commands.list.push(Command::Particles {
        particles: 1,
        tex: None,
    });
    let mut scene = state(vec![root, child, decoration, hidden]);
    let mut meta = ItemMetaTable {
        grant: Some(ItemMetaGrant {
            fields: vec!["instance_id".into(), "mouse_filter".into()],
            ..Default::default()
        }),
        ..Default::default()
    };
    for id in [1, 2, 3] {
        meta.rows.insert(
            id,
            ItemMetaRow::Node(Box::new([
                ItemMetaCol::Str(id.to_string().into()),
                ItemMetaCol::Uint(0),
            ])),
        );
    }
    let mut movement = movement::Movement::default();
    let observe = |m: &mut movement::Movement, scene: &ResolvedState| {
        m.observe_scene(
            scene,
            &TxDelta::default(),
            &meta,
            None,
            geom::IDENTITY,
            [640., 360.],
            1,
        );
    };
    let ids = json!(["1", "2", "3"]);
    observe(&mut movement, &scene);
    assert_eq!(movement.bounds(&ids), json!([]));
    movement.applied();
    movement.capture_native_bounds(&scene, std::iter::empty(), false, |_| true);
    let initial = movement.bounds(&ids);
    assert_eq!(initial[0]["bounds"], json!([0., 0., 80., 50.]));
    assert_eq!(initial[2]["bounds"], json!([0., 0., 5., 5.]));
    let a = applied(&scene, &[], None);
    for (i, row) in initial.as_array().unwrap().iter().enumerate() {
        assert_eq!(
            row["bounds"],
            json!(a.query_subtree_rect(&scene, i as u32 + 1))
        );
    }
    assert_eq!(
        movement.bounds(&json!(["missing", "2"])),
        json!([initial[1]])
    );
    assert_eq!(movement.bounds(&json!(["1", "1"])), json!([]));
    assert_eq!(movement.bounds(&json!(vec!["1"; 65])), json!([]));
    // The combined answer equals the separate ones, and a refused list costs no other.
    let many = json!(vec!["1"; 65]);
    let request = json!({"op":"evidence","prior":["2","missing"],"next":many,"recent":ids});
    let answer: serde_json::Value =
        serde_json::from_str(&movement.request(&request.to_string())).unwrap();
    assert_eq!(
        answer,
        json!({
            "picture": movement.picture(),
            "priorPoses": movement.poses(&json!(["2", "missing"])),
            "nextRoots": [],
            "recentRoots": movement.roots(&ids),
            "recentPoses": movement.poses(&ids),
        })
    );
    // Item 3 ignores its parents' pose, so it has a root and no pose.
    assert_eq!(answer["recentRoots"].as_array().unwrap().len(), 3);
    assert_eq!(answer["recentPoses"].as_array().unwrap().len(), 2);
    scene.seq += 1;
    scene.items.get_mut(&2).unwrap().xform[4] += 20.;
    observe(&mut movement, &scene);
    assert_eq!(movement.bounds(&ids), initial);
    movement.applied();
    movement.capture_native_bounds(&scene, std::iter::empty(), false, |_| true);
    assert_eq!(
        movement.bounds(&ids)[0]["bounds"],
        json!([0., 0., 100., 50.])
    );

    // A known sibling remains usable, but no partial union of the parent can escape.
    scene.items.get_mut(&4).unwrap().visible = true;
    observe(&mut movement, &scene);
    movement.applied();
    movement.capture_native_bounds(&scene, std::iter::empty(), false, |_| true);
    let rows = movement.bounds(&ids);
    assert_eq!(rows.as_array().unwrap().len(), 2);
    assert_eq!(rows[0]["instanceId"], "2");
    movement.capture_native_bounds(&scene, std::iter::once(2), false, |_| true);
    assert_eq!(movement.bounds(&ids), json!([initial[2]]));
    movement.invalidate();
    assert_eq!(movement.bounds(&ids), json!([]));
}

#[test]
fn movement_culls_with_the_root_views_mask() {
    use crate::item_meta::{ItemMetaCol, ItemMetaGrant, ItemMetaRow, ItemMetaTable};
    let mut scene = state(vec![control(
        1,
        in_canvas(CANVAS),
        0,
        at(10., 20.),
        [80., 50.],
        true,
    )]);
    scene.items.get_mut(&1).unwrap().visibility_layer = 2;
    let mut meta = ItemMetaTable {
        grant: Some(ItemMetaGrant {
            fields: vec!["instance_id".into(), "mouse_filter".into()],
            ..Default::default()
        }),
        ..Default::default()
    };
    meta.rows.insert(
        1,
        ItemMetaRow::Node(Box::new([
            ItemMetaCol::Str("1".into()),
            ItemMetaCol::Uint(0),
        ])),
    );
    // Only a drag or drop target's hit test reads the mask: `bounds` mirrors Godot's
    // `query_subtree_rect`, which ignores it.
    let rows = serde_json::json!([{"root":"1","instanceId":"1","itemGeneration":1,"handle":"target",
        "generation":1,"order":1,"flags":3,"bounds":[0,0,80,50],"pose":[1,0,0,1,10,20],
        "drawn":[1,0,0,1,10,20],"raised":false}]);
    let picks = |scene: &ResolvedState, mask: u32| {
        let mut m = movement::Movement::default();
        m.observe_scene(
            scene,
            &TxDelta::default(),
            &meta,
            None,
            geom::IDENTITY,
            [640., 360.],
            mask,
        );
        m.applied();
        assert!(m.replace(scene.frame, &rows));
        m.pick(50., 40.)["handle"] == "target"
    };
    assert!(picks(&scene, u32::MAX));
    assert!(!picks(&scene, 1));
    let view = |canvas_cull_mask| {
        Some(RootView {
            canvas_cull_mask,
            snap_2d: [false; 2],
            clear_color: [0.; 4],
        })
    };
    // The session's mask no longer counts, either way.
    scene.root_view = view(1);
    assert!(!picks(&scene, u32::MAX));
    scene.root_view = view(2);
    assert!(picks(&scene, 1));
}

// Catches stale retained records, including generation changes hidden in a
// coalesced picture, and stale content rectangles and stable attachment order.
#[test]
fn movement_delta_matches_full_rebuild_across_skipped_pictures() {
    use crate::item_meta::{ItemMetaCol, ItemMetaGrant, ItemMetaRow, ItemMetaTable};
    use serde_json::json;

    for seed in [13u32, 729, 0xabcd] {
        let mut random = seed;
        let mut next = || {
            random = random.wrapping_mul(1664525).wrapping_add(1013904223);
            random
        };
        let mut child = node(2, in_item(1), 0, geom::IDENTITY, None, None);
        child.commands.list.push(Command::TextureRect {
            tex: Some(10),
            tile: false,
            transpose: false,
            rect: [0., 0., 20., 30.],
            modulate: [1.; 4],
        });
        child.clip = true;
        let mut scene = state(vec![
            control(1, in_canvas(CANVAS), 0, geom::IDENTITY, [20., 30.], true),
            child,
            control(3, in_canvas(CANVAS), 0, geom::IDENTITY, [20., 30.], true),
        ]);
        let mut meta = ItemMetaTable {
            grant: Some(ItemMetaGrant {
                fields: vec!["mouse_filter".into(), "instance_id".into()],
                ..Default::default()
            }),
            ..Default::default()
        };
        let row = |instance: u32, mouse| {
            ItemMetaRow::Node(Box::new([
                ItemMetaCol::Uint(mouse),
                ItemMetaCol::Str(instance.to_string().into()),
            ]))
        };
        for id in 1..=3 {
            meta.rows.insert(id, row(id, 0));
        }

        let mut retained = movement::Movement::default();
        let mut reference = movement::Movement::default();
        let mut mask = 1;
        let mut viewport = geom::IDENTITY;
        let mut texture_available = true;
        for step in 0..=120 {
            let mut delta = TxDelta {
                seq: scene.seq + 1,
                ..Default::default()
            };
            let mut rows = Vec::new();
            let mut full_meta = false;
            match step % 12 {
                0 => {
                    delta.full = true;
                    // Change a cull mask on some full and non-full observations.
                    if next() & 4 != 0 {
                        mask ^= 2;
                    }
                }
                1 => {
                    // Duplicate the ancestor of item 2. Its own generation must
                    // remain valid when ambiguity first appears.
                    scene.items.insert(
                        4,
                        control(4, in_canvas(CANVAS), 0, geom::IDENTITY, [5., 5.], true),
                    );
                    scene.canvases.get_mut(&CANVAS).unwrap().items.push(4);
                    meta.rows.insert(4, row(1, 0));
                    rows.push(4);
                    delta.items_upserted.push(4);
                    delta.canvases_upserted.push(CANVAS);
                }
                2 => {
                    scene.items.remove(&4);
                    scene
                        .canvases
                        .get_mut(&CANVAS)
                        .unwrap()
                        .items
                        .retain(|&id| id != 4);
                    meta.rows.remove(&4);
                    delta.items_removed.push(4);
                    // A merged superset may list the same id in both lists.
                    delta.items_upserted.push(4);
                    delta.canvases_upserted.push(CANVAS);
                }
                3 | 4 => {
                    let old = scene.items[&2].parent.unwrap().id;
                    let parent = if old == 1 { 3 } else { 1 };
                    scene.items.get_mut(&old).unwrap().children.clear();
                    scene.items.get_mut(&parent).unwrap().children.push(2);
                    scene.items.get_mut(&2).unwrap().parent = Some(in_item(parent));
                    delta.items_upserted.extend([1, 2, 3]);
                }
                5 => {
                    meta.rows.insert(3, row(3 + next() % 2, next() % 3));
                    rows.push(3);
                    // Availability can change while the texture entry stays the same.
                    texture_available = !texture_available;
                }
                6 => {
                    if scene.textures.contains_key(&10) {
                        scene.textures.remove(&10);
                        delta.textures_removed.push(10);
                    } else {
                        let kind = if next() & 8 == 0 {
                            TextureKind::Image
                        } else {
                            TextureKind::Proxy
                        };
                        let mut texture = super::surface_tests::texture(10, kind, None, None);
                        texture.width = 16;
                        texture.height = 16;
                        scene.textures.insert(10, texture);
                        delta.textures_upserted.push(10);
                    }
                }
                7 => {
                    let id = 1 + next() % 3;
                    let item = scene.items.get_mut(&id).unwrap();
                    item.draw_index = i64::from(next() % 3);
                    item.z_index = i64::from(next() % 8);
                    item.z_relative = next() & 4 != 0;
                    item.behind = next() & 8 != 0;
                    item.xform[4] = (next() % 80) as f32;
                    match &mut item.commands.list[0] {
                        Command::Rect { rect, .. } | Command::TextureRect { rect, .. } => {
                            rect[2] = (1 + next() % 40) as f32;
                        }
                        _ => unreachable!(),
                    }
                    delta.items_upserted.push(id);
                    delta.items_commands.push(id);
                }
                8 => {
                    mask ^= 1;
                    viewport[4] = (next() % 17) as f32;
                }
                9 => {
                    full_meta = true;
                    meta.rows.insert(1, row(1, next() % 3));
                }
                10 => {
                    // Simulate accept succeeding before an adapter error skips observe.
                    delta.seq += 1;
                    scene.items.get_mut(&1).unwrap().xform[5] += 5.;
                }
                _ => {
                    scene.canvases.get_mut(&CANVAS).unwrap().items.reverse();
                    delta.canvases_upserted.push(CANVAS);
                }
            }
            scene.seq = delta.seq;
            scene.frame += 1;
            let prior = retained.roots(&json!(["2"]));
            retained.observe_scene(
                &scene,
                &delta,
                &meta,
                (!full_meta).then_some(rows.as_slice()),
                viewport,
                [640., 360.],
                mask,
            );
            reference.observe_scene(&scene, &delta, &meta, None, viewport, [640., 360.], mask);
            retained.assert_matches(&reference);
            // Draw the duplicate transition in one cycle, coalesce it in another.
            if step % 12 != 1 || step % 24 == 1 {
                retained.applied();
                reference.applied();
                let animated = (step % 7 == 0).then_some(2);
                retained.capture_native_bounds(
                    &scene,
                    animated.into_iter(),
                    step % 12 == 5,
                    |_| texture_available,
                );
                reference.capture_native_bounds(&scene, animated.into_iter(), true, |_| {
                    texture_available
                });
                if step % 24 == 1 {
                    assert_eq!(retained.roots(&json!(["2"])), prior);
                }
            }
            retained.assert_matches(&reference);
        }
    }
}

// Catches any return to rebuilding, copying or capturing the whole picture
// for a one-item delta, without relying on machine timing.
#[test]
fn movement_single_item_delta_visits_only_changed_nodes() {
    use crate::item_meta::{ItemMetaCol, ItemMetaGrant, ItemMetaRow, ItemMetaTable};
    use movement::{Movement, MovementWork};

    let mut scene = state(
        (1..=2000)
            .map(|id| {
                let parent = if id == 1001 {
                    in_item(1000)
                } else {
                    in_canvas(CANVAS)
                };
                control(id, parent, i64::from(id), geom::IDENTITY, [10., 10.], true)
            })
            .collect(),
    );
    scene.seq = 1;
    scene.frame = 1;
    let root = scene.items.get_mut(&1000).unwrap();
    root.custom_rect = false;
    root.custom_rect_rect = [0.; 4];
    root.clip = true;
    let mut meta = ItemMetaTable {
        grant: Some(ItemMetaGrant {
            fields: vec!["instance_id".into(), "mouse_filter".into()],
            ..Default::default()
        }),
        ..Default::default()
    };
    meta.rows.insert(
        1000,
        ItemMetaRow::Node(Box::new([
            ItemMetaCol::Str("root".into()),
            ItemMetaCol::Uint(0),
        ])),
    );
    let mut movement = Movement::default();
    movement.observe_scene(
        &scene,
        &TxDelta {
            seq: scene.seq,
            full: true,
            ..Default::default()
        },
        &meta,
        None,
        geom::IDENTITY,
        [640., 360.],
        u32::MAX,
    );
    movement.applied();
    movement.capture_native_bounds(&scene, std::iter::empty(), false, |_| true);
    assert_eq!(
        movement.take_work(),
        MovementWork {
            observed: 2000,
            applied: 2000,
            captured: 2000,
            child_lists_copied: 2000,
            names_copied: 1,
            fallback_rects_computed: 1
        }
    );

    scene.seq += 1;
    scene.frame += 1;
    let item = scene.items.get_mut(&1000).unwrap();
    item.commands.list = vec![Command::Rect {
        aa: false,
        rect: [0., 0., 15., 10.],
        color: [1.; 4],
    }];
    item.content_version += 1;
    let delta = TxDelta {
        seq: scene.seq,
        items_upserted: vec![1000],
        items_commands: vec![1000],
        ..Default::default()
    };
    movement.observe_scene(
        &scene,
        &delta,
        &meta,
        Some(&[]),
        geom::IDENTITY,
        [640., 360.],
        u32::MAX,
    );
    movement.applied();
    movement.capture_native_bounds(&scene, std::iter::empty(), false, |_| true);
    assert_eq!(
        movement.take_work(),
        MovementWork {
            observed: 1,
            applied: 1,
            captured: 1,
            fallback_rects_computed: 1,
            ..Default::default()
        }
    );

    let (children, name) = movement.shared_node_data(1000);
    // A pose-only transaction must retain the shared name and nonempty child
    // list, and must not lower the fallback input rectangle again.
    scene.seq += 1;
    scene.frame += 1;
    scene.items.get_mut(&1000).unwrap().xform[4] += 10.;
    let delta = TxDelta {
        seq: scene.seq,
        items_upserted: vec![1000],
        ..Default::default()
    };
    movement.observe_scene(
        &scene,
        &delta,
        &meta,
        Some(&[]),
        geom::IDENTITY,
        [640., 360.],
        u32::MAX,
    );
    movement.applied();
    movement.capture_native_bounds(&scene, std::iter::empty(), false, |_| true);
    let (new_children, new_name) = movement.shared_node_data(1000);
    assert!(std::sync::Arc::ptr_eq(&children, &new_children));
    assert!(std::sync::Arc::ptr_eq(&name, &new_name));
    assert_eq!(
        movement.take_work(),
        MovementWork {
            observed: 1,
            applied: 1,
            captured: 1,
            ..Default::default()
        }
    );
}
