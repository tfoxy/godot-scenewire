//! Generate the browser pick vectors with:
//! UPDATE_PICK_SNAPSHOT_GOLDENS=1 cargo test --offline --release --test pick_snapshot golden_vectors
//! Format the emitted JSON with the repo formatter before committing the vectors.

use std::path::Path;

use render_stream_core::apply::geom::{self, Rect, Xform};
use render_stream_core::apply::overrides::{PickOrder, Refresh, HIT_IGNORE, HIT_INPUT};
use render_stream_core::apply::payloads::PayloadStore;
use render_stream_core::apply::pick_snapshot::{PickSnapshot, PickSnapshotCache};
use render_stream_core::apply::{Applier, Viewport};
use render_stream_core::state::{
    Canvas, Command, Commands, Filter, Id, Item, Origin, Parent, ParentKind, Repeat, ResolvedState,
    TxDelta,
};
use serde_json::{json, Value};

fn translated(x: f32, y: f32) -> Xform {
    [1.0, 0.0, 0.0, 1.0, x, y]
}

fn item(id: Id, parent: Option<Id>, xform: Xform, rect: Rect, drawn: bool) -> Item {
    Item {
        id,
        origin: Origin::Created,
        parent: Some(parent.map_or(
            Parent {
                kind: ParentKind::Canvas,
                id: 1,
            },
            |id| Parent {
                kind: ParentKind::Item,
                id,
            },
        )),
        children: Vec::new(),
        visible: true,
        draw_index: i64::from(id),
        z_index: 0,
        z_relative: true,
        behind: false,
        clip: false,
        custom_rect: true,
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
        custom_rect_rect: rect,
        commands: Commands {
            list: if drawn {
                vec![Command::Rect {
                    aa: false,
                    rect,
                    color: [1.0; 4],
                }]
            } else {
                Vec::new()
            },
            ..Commands::default()
        },
    }
}

fn state(items: Vec<Item>) -> ResolvedState {
    let mut state = ResolvedState::empty(13);
    for (id, layer) in [(1, 0), (2, 1)] {
        state.canvases.insert(
            id,
            Canvas {
                id,
                layer,
                sublayer: 0,
                root: id == 1,
                origin: Origin::RootQuery,
                attached: true,
                items: Vec::new(),
                xform: geom::IDENTITY,
                modulate: [1.0; 4],
            },
        );
    }
    let parents: Vec<_> = items.iter().map(|it| (it.id, it.parent.unwrap())).collect();
    for it in items {
        state.items.insert(it.id, it);
    }
    for (id, parent) in parents {
        match parent.kind {
            ParentKind::Canvas => state.canvases.get_mut(&parent.id).unwrap().items.push(id),
            ParentKind::Item => state.items.get_mut(&parent.id).unwrap().children.push(id),
        }
    }
    state
}

fn clipped_scene(identity: bool) -> ResolvedState {
    let mut outer = item(11, None, geom::IDENTITY, [0., 0., 110., 70.], false);
    outer.clip = true;
    let mut inner = item(
        12,
        Some(11),
        [1., 0.25, -0.5, 1., 30., 12.],
        [0., 0., 45., 24.],
        false,
    );
    inner.clip = true;
    inner.use_identity_transform = identity;
    let face = item(
        13,
        Some(12),
        translated(-12., -8.),
        [0., 0., 85., 50.],
        true,
    );
    let mut overlay = item(14, None, translated(95., 0.), [0., 0., 45., 60.], false);
    overlay.parent.as_mut().unwrap().id = 2;
    state(vec![outer, inner, face, overlay])
}

fn proxy_scene(identity: bool) -> ResolvedState {
    let root = item(21, None, geom::IDENTITY, [0., 0., 120., 100.], false);
    let child = item(22, Some(21), translated(10., 5.), [0., 0., 65., 65.], false);
    let front = item(24, Some(21), translated(20., 10.), [0., 0., 85., 48.], true);
    let mut nested = item(23, Some(22), translated(12., 12.), [0., 0., 35., 40.], true);
    nested.use_identity_transform = identity;
    let mut background = item(25, None, geom::IDENTITY, [0., 0., 160., 120.], true);
    background.draw_index = 0;
    state(vec![background, root, child, nested, front])
}

const LOW_Z: Id = 31;
const HIGH_Z: Id = 32;
const RAISE_FILTERS: &[(Id, u8)] = &[(LOW_Z, HIT_INPUT), (HIGH_Z, HIT_INPUT)];

fn raise_scene(identity: bool) -> ResolvedState {
    let mut low = item(LOW_Z, None, translated(8., 6.), [0., 0., 64., 58.], true);
    low.z_index = -10;
    low.use_identity_transform = identity;
    let mut high = item(HIGH_Z, None, translated(16., 12.), [0., 0., 64., 58.], true);
    high.z_index = 10;
    state(vec![low, high])
}

fn row(xform: Xform, outset: Rect) -> [f32; 16] {
    let [a, b, c, d, tx, ty] = xform;
    let [l, t, r, btm] = outset;
    [a, b, c, d, tx, ty, 1., 1., 1., 1., 1., 0., l, t, r, btm]
}

fn raise_row(raised: bool) -> [f32; 16] {
    let mut values = row(translated(3., -2.), [0.; 4]);
    values[11] = if raised { 4. } else { 0. };
    values
}

fn applied(
    state: &ResolvedState,
    order: PickOrder,
    filters: &[(Id, u8)],
    overrides: &[(Id, [f32; 16])],
) -> Applier {
    let mut applier = Applier::new(Viewport {
        width: 161,
        height: 121,
        clear: [0.; 4],
        global_xform: geom::IDENTITY,
        cull_mask: u32::MAX,
        format: gsw_canvas_draw_list::Format::Rgba8,
    });
    let ids: Vec<_> = overrides.iter().map(|&(id, _)| id).collect();
    let rows: Vec<_> = overrides.iter().flat_map(|&(_, row)| row).collect();
    applier.set_overrides(&ids, &rows).unwrap();
    let (ids, values): (Vec<_>, Vec<_>) = filters.iter().copied().unzip();
    applier.set_hit_filters(&ids, &values).unwrap();
    applier.set_pick_order(order);
    applier.apply(
        state,
        &TxDelta {
            full: true,
            canvases_upserted: state.canvases.keys().copied().collect(),
            items_upserted: state.items.keys().copied().collect(),
            items_commands: state.items.keys().copied().collect(),
            ..TxDelta::default()
        },
        &PayloadStore::default(),
    );
    applier
}

const CLIP_FILTERS: &[(Id, u8)] = &[
    (11, HIT_INPUT),
    (12, HIT_INPUT),
    (13, HIT_INPUT),
    (14, HIT_INPUT),
];
const PROXY_FILTERS: &[(Id, u8)] = &[
    (21, HIT_INPUT),
    (22, HIT_INPUT),
    (23, HIT_IGNORE),
    (24, HIT_IGNORE),
];

fn clip_overrides(outset: bool) -> Vec<(Id, [f32; 16])> {
    vec![
        (11, row([1.1, 0.05, 0., 1., 4., 3.], [0.; 4])),
        (
            12,
            row(
                translated(-3., 2.),
                if outset { [10., 8., 17., 9.] } else { [0.; 4] },
            ),
        ),
    ]
}

fn proxy_overrides() -> Vec<(Id, [f32; 16])> {
    vec![
        (21, row(translated(4., 3.), [0.; 4])),
        (22, row([1.1, -0.1, 0.05, 1., 3.5, -1.25], [0.; 4])),
    ]
}

fn assert_parity(
    applier: &Applier,
    state: &ResolvedState,
    points: impl IntoIterator<Item = [f32; 2]>,
) {
    let snapshot = PickSnapshot::build(applier, state);
    let bits =
        |result: Option<(Option<Id>, [f32; 2])>| result.map(|(id, p)| (id, p.map(f32::to_bits)));
    for [x, y] in points {
        let expected = applier.to_game(state, x, y);
        let got = snapshot.at(x, y);
        assert_eq!(
            bits(got),
            bits(expected),
            "{:?} at ({x}, {y})",
            applier.pick_order()
        );
        if let Some((hit, _)) = got {
            assert_eq!(hit, applier.pick(state, x, y));
        }
    }
}

#[test]
fn pick_snapshot_matches_live_picks_bit_for_bit() {
    let mut rng = 0x12904b52_u32;
    let mut coord = || {
        rng = rng.wrapping_mul(1664525).wrapping_add(1013904223);
        (rng >> 8) as f32 * (200.0 / 16777216.0) - 20.0
    };
    let mut points: Vec<_> = (0..4096).map(|_| [coord(), coord()]).collect();
    points.extend([
        [-0.0, 0.0],
        [0.0, -0.0],
        [20.0, 10.0],
        [22.0, 17.0],
        [32.0, 22.0],
        [110.0, 70.0],
        [111.0, 70.0],
        [f32::INFINITY, 15.0],
        [f32::NAN, 15.0],
    ]);
    for identity in [false, true] {
        let clipped = clipped_scene(identity);
        let proxy = proxy_scene(identity);
        let raised = raise_scene(identity);
        for (state, filters, overrides) in [
            (
                &clipped,
                CLIP_FILTERS,
                vec![clip_overrides(false), clip_overrides(true)],
            ),
            (&proxy, PROXY_FILTERS, vec![proxy_overrides()]),
            (
                &raised,
                RAISE_FILTERS,
                vec![
                    vec![(LOW_Z, raise_row(false))],
                    vec![(LOW_Z, raise_row(true))],
                ],
            ),
        ] {
            for order in [PickOrder::Drawn, PickOrder::Tree] {
                for filters in [&[][..], filters] {
                    for overrides in
                        std::iter::once(&[][..]).chain(overrides.iter().map(Vec::as_slice))
                    {
                        let applier = applied(state, order, filters, overrides);
                        assert_parity(&applier, state, points.iter().copied());
                    }
                }
            }
        }
    }
}

#[test]
fn a_singular_proxy_mapping_has_no_game_point() {
    let state = proxy_scene(false);
    let mut applier = applied(&state, PickOrder::Drawn, PROXY_FILTERS, &[]);
    // The query uses the retained drawing but the current override table.
    applier
        .set_overrides(&[22], &row([0.; 6], [0.; 4]))
        .unwrap();
    assert_eq!(applier.pick(&state, 32.0, 22.0), Some(22));
    assert_eq!(applier.to_game(&state, 32.0, 22.0), None);
    assert_parity(&applier, &state, [[32.0, 22.0], [75.0, 23.0]]);
}

#[test]
fn change_detection_includes_geometry_filters_order_and_ratio() {
    let state = proxy_scene(false);
    let mut applier = applied(&state, PickOrder::Drawn, PROXY_FILTERS, &[]);
    let mut cache = PickSnapshotCache::default();
    let (first, unchanged) = cache.update(PickSnapshot::build(&applier, &state));
    assert!(!unchanged);
    let first_words = first.buffers().0.as_ptr();

    let (next, unchanged) = cache.update(PickSnapshot::build(&applier, &state));
    assert!(unchanged);
    assert_eq!(next.buffers().0.as_ptr(), first_words);

    let mut resized = PickSnapshot::build(&applier, &state);
    resized.set_ratio([81. / 161., 61. / 121.]);
    assert!(!cache.update(resized).1);

    applier.set_hit_filters(&[23], &[HIT_IGNORE]).unwrap();
    assert!(!cache.update(PickSnapshot::build(&applier, &state)).1);
    applier.set_pick_order(PickOrder::Tree);
    assert!(!cache.update(PickSnapshot::build(&applier, &state)).1);
    applier.set_hit_filters(&[23], &[HIT_INPUT]).unwrap();
    cache.update(PickSnapshot::build(&applier, &state));

    applier
        .set_overrides(&[23], &row(translated(4., 3.), [0.; 4]))
        .unwrap();
    assert!(!cache.update(PickSnapshot::build(&applier, &state)).1);
}

#[test]
fn toggling_raise_changes_drawn_snapshots_and_preserves_tree_order() {
    let state = raise_scene(false);
    let payloads = PayloadStore::default();
    let [x, y] = [32.0, 22.0];
    for order in [PickOrder::Drawn, PickOrder::Tree] {
        // The GUI walk follows draw_index. Raise only reorders the attach list.
        let tree = order == PickOrder::Tree;
        let mut applier = applied(&state, order, RAISE_FILTERS, &[(LOW_Z, raise_row(false))]);
        let mut cache = PickSnapshotCache::default();
        cache.update(PickSnapshot::build(&applier, &state));
        assert_eq!(applier.pick(&state, x, y), Some(HIGH_Z));
        assert_parity(&applier, &state, [[x, y]]);

        for raised in [true, false] {
            applier.set_overrides(&[LOW_Z], &raise_row(raised)).unwrap();
            let refreshed = applier.refresh_overrides(&state, &payloads);
            assert_eq!(
                applier.pick(&state, x, y),
                Some(if raised && !tree { LOW_Z } else { HIGH_Z }),
            );
            assert_eq!(refreshed, Refresh::Walked);
            assert_parity(&applier, &state, [[x, y]]);
            assert_eq!(cache.update(PickSnapshot::build(&applier, &state)).1, tree);
            assert!(cache.update(PickSnapshot::build(&applier, &state)).1);
        }
    }
}

fn vector(applier: &Applier, state: &ResolvedState, ratio: [f64; 2]) -> Value {
    let mut snapshot = PickSnapshot::build(applier, state);
    snapshot.set_ratio(ratio);
    let (u32s, f32s) = snapshot.buffers();
    let points = [
        [-0.0, 0.0],
        [5.0, 10.0],
        [20.0, 10.0],
        [32.0, 22.0],
        [32.0 / ratio[0], 22.0 / ratio[1]],
        [70.0, 41.0],
        [75.0 / ratio[0], 23.0 / ratio[1]],
        [90.0, 70.0],
        [110.0, 40.0],
        [129.5, 54.0],
        [160.0 / ratio[0], 120.0 / ratio[1]],
        [900.0, 900.0],
    ];
    let cases: Vec<_> = points
        .into_iter()
        .map(|[x, y]| {
            let bx = (x * ratio[0]) as f32;
            let by = (y * ratio[1]) as f32;
            let to_game = applier.to_game(state, bx, by).map(|(id, [gx, gy])| {
                [
                    id.map_or(-1.0, f64::from),
                    f64::from(gx) / ratio[0],
                    f64::from(gy) / ratio[1],
                ]
            });
            json!({
                "point": [x, y],
                "pick": applier.pick(state, bx, by),
                "toGame": to_game
            })
        })
        .collect();
    json!({
        "order": if u32s[0] == 1 { "tree" } else { "drawn" },
        "ratio": ratio,
        "u32": u32s,
        "f32": f32s,
        "cases": cases,
    })
}

#[test]
fn golden_vectors() {
    let dir = Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../../packages/render-stream-client/test/fixtures/pick-snapshot");
    let update = std::env::var("UPDATE_PICK_SNAPSHOT_GOLDENS").as_deref() == Ok("1");
    if update {
        std::fs::create_dir_all(&dir).unwrap();
    }
    let clipped = clipped_scene(true);
    let proxy = proxy_scene(false);
    let raised = raise_scene(false);
    let ratio = [81. / 161., 61. / 121.];
    for (name, state, applier, ratio) in [
        (
            "tree",
            &clipped,
            applied(
                &clipped,
                PickOrder::Tree,
                CLIP_FILTERS,
                &clip_overrides(true),
            ),
            ratio,
        ),
        (
            "drawn-proxy",
            &proxy,
            applied(&proxy, PickOrder::Drawn, PROXY_FILTERS, &proxy_overrides()),
            [1.0, 1.0],
        ),
        (
            "drawn-unfiltered",
            &clipped,
            applied(&clipped, PickOrder::Tree, &[], &[]),
            [1.0, 1.0],
        ),
        (
            "drawn-singular",
            &proxy,
            {
                let mut applier = applied(&proxy, PickOrder::Drawn, PROXY_FILTERS, &[]);
                applier
                    .set_overrides(&[22], &row([0.; 6], [0.; 4]))
                    .unwrap();
                applier
            },
            [1.0, 1.0],
        ),
        (
            "drawn-raised",
            &raised,
            applied(
                &raised,
                PickOrder::Drawn,
                RAISE_FILTERS,
                &[(LOW_Z, raise_row(true))],
            ),
            [1.0, 1.0],
        ),
        (
            "tree-raised",
            &raised,
            applied(
                &raised,
                PickOrder::Tree,
                RAISE_FILTERS,
                &[(LOW_Z, raise_row(true))],
            ),
            [1.0, 1.0],
        ),
    ] {
        let expected = vector(&applier, state, ratio);
        let path = dir.join(format!("{name}.json"));
        if update {
            std::fs::write(
                &path,
                format!("{}\n", serde_json::to_string_pretty(&expected).unwrap()),
            )
            .unwrap();
        } else {
            let actual = std::fs::read_to_string(&path).unwrap();
            // Keys and labels contain no spaces. Compare the number tokens without reparsing
            // them through a floating-point decoder or depending on indentation.
            assert_eq!(
                actual.split_ascii_whitespace().collect::<String>(),
                expected.to_string(),
                "{}",
                path.display()
            );
        }
    }
}
