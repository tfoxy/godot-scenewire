//! `canvas2d`: how a draw's filter becomes its sampler, and what follows for a draw that samples
//! lower levels: its mark, its program's samplers and maps, the surfaces and the bake.

use super::maps_tests::{
    canvas_texture, entry, info, material, rect_of, scene_delta, step, textures_tx,
};
use super::mips_tests::{chain_len, flagged_body, pattern};
use super::override_tests::{applier, base, C1, C2, P};
use super::programs::{ProgramEntry, ProgramInfo, SamplerDecl};
use super::static_cache::StaticState;
use super::*;
use crate::state::*;
use gsw_canvas_draw_list::{Draw, Sampler, DRAW_LOWER_LEVELS, WHITE_TEXTURE};

/// 8x8 images: with a chain, without the mipmaps flag, and flagged with no level below level 0.
const MIP: Id = 50;
const FLAT: Id = 51;
const CHAINLESS: Id = 52;
const CT: Id = 60;
const CODE: Hash = Hash([0x71; 32]);
const MATERIAL: Id = 40;

const L: u32 = Sampler::LINEAR;
const MIPS: u32 = Sampler::MIPMAP;
const BLEND: u32 = Sampler::MIPMAP_LINEAR;
const ANISOTROPY_8: u32 = 3 << Sampler::ANISOTROPY_SHIFT;

fn grant(blend: MipmapBlend, anisotropy: u8) -> Canvas2dGrant {
    Canvas2dGrant {
        version: 1,
        mipmap_blend: blend,
        anisotropy,
        mipmap_bias: 0.0,
    }
}

fn trilinear() -> Canvas2dGrant {
    grant(MipmapBlend::Linear, 8)
}

/// Texture `id` as an 8x8 RGBA8 image; `mipmaps` with its whole chain.
fn image(s: &mut ResolvedState, store: &mut PayloadStore, id: Id, mipmaps: bool) {
    image_of(s, store, id, mipmaps, id as u8);
}

/// [`image`] with the contents `seed` gives, a new version of the id that already exists.
fn image_of(s: &mut ResolvedState, store: &mut PayloadStore, id: Id, mipmaps: bool, seed: u8) {
    let len = if mipmaps { chain_len(8, 8, 4) } else { 256 };
    let data = pattern(len, seed);
    let (hash, bytes) = flagged_body("RGBA8", 8, 8, mipmaps, &data);
    store
        .provide(&bytes, &hash, crate::wire::LATEST, true)
        .unwrap();
    let version = s.textures.get(&id).map_or(1, |t| t.version + 1);
    s.textures.insert(
        id,
        Texture {
            version,
            hash: Some(hash),
            format: Some("RGBA8".into()),
            width: 8,
            height: 8,
            mipmaps,
            payload_bytes: len as i64,
            ..entry(id, TextureKind::Image)
        },
    );
}

/// `base()` with C1 alone drawing `tex` under `filter`.
fn scene(tex: Id, filter: Filter) -> (ResolvedState, PayloadStore) {
    let mut s = base();
    let mut store = PayloadStore::default();
    store.set_lower_levels(true);
    s.items
        .get_mut(&super::override_tests::G)
        .unwrap()
        .commands
        .list
        .clear();
    for (id, mipmaps) in [(MIP, true), (FLAT, false), (CHAINLESS, true)] {
        image(&mut s, &mut store, id, mipmaps);
    }
    let chainless = s.textures[&CHAINLESS].hash.unwrap();
    let px = store.textures.get_mut(&chainless).unwrap();
    px.lower = Default::default();
    px.lower.looked = true;
    for other in [C2, super::override_tests::Q] {
        s.items.get_mut(&other).unwrap().commands.list.clear();
    }
    let item = s.items.get_mut(&C1).unwrap();
    item.commands = rect_of(tex, false);
    item.texture_filter = filter;
    (s, store)
}

/// An applier under `grant` that has applied `s` once.
fn drawn(
    s: &ResolvedState,
    store: &PayloadStore,
    grant: Option<&Canvas2dGrant>,
    program: Option<ProgramInfo>,
) -> Applier {
    let mut a = applier();
    a.set_canvas2d(grant);
    if let Some(program) = program {
        a.set_program(CODE, ProgramEntry::Ready(program));
    }
    step(&mut a, s, &scene_delta(s), store);
    a
}

fn only_draw(a: &Applier) -> Draw {
    assert_eq!(a.list.draws.len(), 1);
    a.list.draws[0]
}

fn marked(d: &Draw) -> bool {
    d.flags & DRAW_LOWER_LEVELS != 0
}

#[test]
fn every_filter_describes_its_sampler_with_one_level_and_with_several() {
    let filters = [
        (Filter::Nearest, 0, None),
        (Filter::Linear, L, None),
        (Filter::NearestMipmaps, 0, Some(false)),
        (Filter::LinearMipmaps, L, Some(false)),
        (Filter::NearestMipmapsAnisotropic, 0, Some(true)),
        (Filter::LinearMipmapsAnisotropic, L, Some(true)),
    ];
    let grants = [
        (None, 0, 0),
        (Some(trilinear()), MIPS | BLEND, ANISOTROPY_8),
        (Some(grant(MipmapBlend::Nearest, 1)), MIPS, 0),
    ];
    for (filter, within, mipmap) in filters {
        for (tex, levels) in [(MIP, true), (FLAT, false), (CHAINLESS, false)] {
            for (grant, bits, anisotropy) in grants {
                // The item's own filter, and the viewport's default through the item.
                for own in [true, false] {
                    let (mut s, store) = scene(tex, if own { filter } else { Filter::Default });
                    s.default_texture_filter = filter;
                    let a = drawn(&s, &store, grant.as_ref(), None);
                    let sampled = match mipmap.filter(|_| levels) {
                        Some(true) => bits | anisotropy,
                        Some(false) => bits,
                        None => 0,
                    };
                    let case = format!("{filter:?} {tex} {grant:?} {own}");
                    let d = only_draw(&a);
                    assert_eq!(d.sampler, within | sampled, "{case}");
                    assert_eq!(marked(&d), sampled != 0, "{case}");
                    assert_eq!(a.levels.wanted.contains(&tex), sampled != 0, "{case}");
                    // Only a session without the grant draws level 0 in place of levels.
                    let level0 = a.shortcut_totals.contains_key("slice-mipmaps-level0");
                    assert_eq!(level0, grant.is_none() && tex != FLAT, "{case}");
                }
            }
        }
    }
}

/// A body stored before the grant was not looked through for levels: the texture's flag decides.
#[test]
fn a_texture_without_the_flag_is_plain_before_its_body_is_looked_through() {
    let (s, mut store) = scene(FLAT, Filter::LinearMipmaps);
    let hash = s.textures[&FLAT].hash.unwrap();
    store.textures.get_mut(&hash).unwrap().lower = Default::default();
    let a = drawn(&s, &store, Some(&trilinear()), None);
    let d = only_draw(&a);
    assert_eq!((d.sampler, marked(&d)), (L, false));
    assert!(!a.levels.wanted.contains(&FLAT));
}

#[test]
fn a_canvas_textures_own_filter_decides_over_the_items() {
    for (item, own, sampled) in [
        (Filter::Nearest, Filter::LinearMipmaps, L | MIPS | BLEND),
        (Filter::LinearMipmaps, Filter::Nearest, 0),
        (Filter::LinearMipmaps, Filter::Default, L | MIPS | BLEND),
    ] {
        let (mut s, store) = scene(CT, item);
        canvas_texture(&mut s, CT, Some(MIP), None, [1.0; 4]);
        s.textures
            .get_mut(&CT)
            .unwrap()
            .canvas
            .as_mut()
            .unwrap()
            .filter = own;
        let a = drawn(&s, &store, Some(&trilinear()), None);
        assert_eq!(only_draw(&a).sampler, sampled, "{item:?} {own:?}");
    }
}

#[test]
fn a_reduced_texture_takes_the_plain_filter_and_is_counted() {
    let (s, store) = scene(MIP, Filter::LinearMipmaps);
    let mut a = applier();
    a.set_canvas2d(Some(&trilinear()));
    a.max_texture_side = 4;
    step(&mut a, &s, &scene_delta(&s), &store);
    let d = only_draw(&a);
    assert_eq!((d.sampler, marked(&d)), (L, false));
    a.settle_levels(&store);
    assert_eq!(a.shortcut_totals["texture-levels-reduced"], 1);
}

#[test]
fn a_viewports_picture_takes_the_plain_filter() {
    let mut s = super::surface_tests::scene();
    s.items.get_mut(&10).unwrap().texture_filter = Filter::LinearMipmaps;
    let mut store = PayloadStore::default();
    store.set_lower_levels(true);
    let a = drawn(&s, &store, Some(&trilinear()), None);
    let d = only_draw(&a);
    assert_eq!((d.texture, d.sampler, marked(&d)), (100, L, false));
}

#[test]
fn a_mipmaps_flag_that_changes_under_an_id_changes_its_samplers() {
    let (mut s, mut store) = scene(FLAT, Filter::LinearMipmaps);
    let mut a = drawn(&s, &store, Some(&trilinear()), None);
    for (mipmaps, sampled) in [(true, L | MIPS | BLEND), (false, L)] {
        image(&mut s, &mut store, FLAT, mipmaps);
        let d = textures_tx(&mut s, &[FLAT]);
        step(&mut a, &s, &d, &store);
        assert_eq!(only_draw(&a).sampler, sampled, "{mipmaps}");
        assert_eq!(marked(&only_draw(&a)), mipmaps);
    }
}

fn sampler(name: &str, mipmaps: bool, anisotropic: bool) -> SamplerDecl {
    SamplerDecl {
        name: name.into(),
        glsl_name: None,
        linear: mipmaps.then_some(true),
        repeat: None,
        mipmaps,
        anisotropic,
        default: WHITE_TEXTURE,
        global: false,
    }
}

/// C1 drawing `tex` (nearest) with a program whose samplers name `values`.
fn program_scene(
    values: &[(&str, Id)],
    samplers: Vec<SamplerDecl>,
) -> (ResolvedState, PayloadStore, ProgramInfo) {
    let (mut s, store) = scene(MIP, Filter::Nearest);
    material(&mut s, MATERIAL, CODE);
    s.materials.get_mut(&MATERIAL).unwrap().params = values
        .iter()
        .map(|&(name, id)| Param {
            name: name.into(),
            ty: VariantType::Rid,
            value: ParamValue::Tex(id),
        })
        .collect();
    s.items.get_mut(&C1).unwrap().material = Some(MATERIAL);
    let mut program = info(7, false);
    program.samplers = samplers;
    (s, store, program)
}

#[test]
fn a_programs_sampler_follows_its_own_hint_and_marks_its_draws() {
    let values = [("hinted", MIP), ("bare", MIP), ("flat", FLAT)];
    let decls = || {
        vec![
            sampler("hinted", true, true),
            sampler("bare", false, false),
            sampler("flat", true, false),
        ]
    };
    for grant in [None, Some(trilinear())] {
        let (s, store, program) = program_scene(&values, decls());
        // One apply: the slot is filled after the first assembly.
        let a = drawn(&s, &store, grant.as_ref(), Some(program));
        let d = only_draw(&a);
        let bits: Vec<u32> = a.list.bindings[d.program as usize - 1]
            .samplers
            .iter()
            .map(|s| s.sampler)
            .collect();
        let hinted = if grant.is_some() {
            L | MIPS | BLEND | ANISOTROPY_8
        } else {
            L
        };
        // Without a hint a canvas sampler is plain linear, whatever the item's filter.
        assert_eq!(bits, [hinted, L, L], "{grant:?}");
        // The draw's own texture is nearest: the mark is for the program's sampler.
        assert_eq!((d.sampler, marked(&d)), (0, grant.is_some()), "{grant:?}");
    }
}

#[test]
fn a_programs_meta_states_its_samplers_mipmap_hints() {
    let meta = r#"{"blend":"mix","lightMode":"normal","uniforms":[],"samplers":[{"name":"a","filter":"linear","mipmaps":true,"anisotropic":true,"repeat":null,"default":"white"},{"name":"b","filter":"linear","mipmaps":true,"repeat":null,"default":"white"},{"name":"c","filter":null,"repeat":null,"default":"white"}]}"#;
    let info = ProgramInfo::from_meta_json(8, meta).unwrap();
    let hints: Vec<_> = info
        .samplers
        .iter()
        .map(|s| (s.mipmaps, s.anisotropic))
        .collect();
    assert_eq!(hints, [(true, true), (true, false), (false, false)]);
}

#[test]
fn a_map_samples_as_the_draws_filter_where_it_has_levels() {
    for (map, sampled) in [(MIP, L | MIPS | BLEND), (FLAT, L)] {
        let (mut s, store) = scene(CT, Filter::LinearMipmaps);
        canvas_texture(&mut s, CT, Some(FLAT), Some(map), [1.0; 4]);
        material(&mut s, MATERIAL, CODE);
        s.items.get_mut(&C1).unwrap().material = Some(MATERIAL);
        let a = drawn(&s, &store, Some(&trilinear()), Some(info(7, true)));
        let d = only_draw(&a);
        let samplers = &a.list.bindings[d.program as usize - 1].samplers;
        assert_eq!(
            (samplers[0].texture, samplers[0].sampler),
            (map as u32, sampled)
        );
        assert_eq!((d.sampler, marked(&d)), (L, map == MIP), "{map}");
    }
}

#[test]
fn a_nonzero_bias_is_counted_and_not_applied() {
    let (s, store) = scene(MIP, Filter::LinearMipmaps);
    for (bias, counted) in [(0.0, None), (-0.5, Some(&1))] {
        let grant = Canvas2dGrant {
            mipmap_bias: bias,
            ..trilinear()
        };
        let a = drawn(&s, &store, Some(&grant), None);
        assert_eq!(
            a.shortcut_totals.get("mipmap-bias-ignored"),
            counted,
            "{bias}"
        );
        assert_eq!(only_draw(&a).sampler, L | MIPS | BLEND);
    }
}

/// The surfaces ordered for the next draw, with whether each clears.
fn ordered(a: &Applier) -> Vec<(u32, bool)> {
    let set = a.surfaces.as_ref().unwrap();
    set.passes()
        .map(|(l, clear)| (l.target.surface, clear))
        .collect()
}

/// The draw ran: the lists are consumed, the levels not yet queued.
fn executed(a: &mut Applier) {
    a.list.consumed();
    a.surfaces.as_mut().unwrap().consumed();
}

/// The root draws viewport 5, which draws viewport 6, whose canvas draws MIP with `filter`.
fn nested(filter: Filter, clear: ViewportClear) -> (ResolvedState, PayloadStore) {
    use super::surface_tests::{canvas, item, on, surface, tex_rect, texture};
    let mut s = super::surface_tests::scene();
    let mut store = PayloadStore::default();
    store.set_lower_levels(true);
    image(&mut s, &mut store, MIP, true);
    s.canvases.insert(3, canvas(3, false, vec![30]));
    s.items
        .insert(20, item(20, on(2), tex_rect(101, [0.0, 0.0, 16.0, 8.0])));
    s.items
        .insert(30, item(30, on(3), tex_rect(MIP, [0.0, 0.0, 4.0, 4.0])));
    s.items.get_mut(&30).unwrap().texture_filter = filter;
    s.textures
        .insert(101, texture(101, TextureKind::Viewport, Some(6), None));
    s.viewports.insert(6, surface(6, 5, &[3], [16, 8]));
    s.viewports.get_mut(&6).unwrap().clear = clear;
    (s, store)
}

#[test]
fn levels_queued_after_the_apply_render_the_surfaces_that_sample_them() {
    for (filter, clear, expected) in [
        // The surface that samples the texture, then the one that samples that surface.
        (
            Filter::LinearMipmaps,
            ViewportClear::Always,
            vec![(6, true), (5, true)],
        ),
        (Filter::Linear, ViewportClear::Always, vec![]),
        // An accumulating surface would draw over itself: it waits until it is next due.
        (Filter::LinearMipmaps, ViewportClear::Never, vec![]),
    ] {
        let (s, store) = nested(filter, clear);
        let mut a = drawn(&s, &store, Some(&trilinear()), None);
        executed(&mut a);
        a.settle_levels(&store);
        assert_eq!(ordered(&a), expected, "{filter:?} {clear:?}");
    }
}

#[test]
fn a_surface_added_after_the_apply_takes_its_place_before_one_already_ordered() {
    use super::surface_tests::{canvas, item, on, rect, surface, texture};
    let (mut s, store) = nested(Filter::LinearMipmaps, ViewportClear::Always);
    // Viewport 7 samples no surface and no level, and comes after 5 and 6 in Godot's order.
    s.canvases.insert(4, canvas(4, false, vec![40]));
    s.items
        .insert(40, item(40, on(4), rect([0.0, 0.0, 4.0, 4.0])));
    s.viewports.insert(7, surface(7, 0, &[4], [8, 8]));
    s.textures
        .insert(102, texture(102, TextureKind::Viewport, Some(7), None));
    s.canvases.get_mut(&1).unwrap().items.push(11);
    s.items.insert(11, item(11, on(1), rect_of(102, false)));
    let mut a = drawn(&s, &store, Some(&trilinear()), None);
    executed(&mut a);
    // The next apply orders viewport 7 alone.
    let changed = s.items.get_mut(&40).unwrap();
    changed.commands = rect([0.0, 0.0, 2.0, 2.0]);
    changed.content_version += 1;
    let delta = TxDelta {
        items_upserted: vec![40],
        items_commands: vec![40],
        ..TxDelta::default()
    };
    step(&mut a, &s, &delta, &store);
    assert_eq!(ordered(&a), [(7, true)]);
    a.settle_levels(&store);
    assert_eq!(ordered(&a), [(6, true), (5, true), (7, true)]);
}

#[test]
fn levels_queued_after_a_bake_render_the_bake_again() {
    let (mut s, store) = scene(MIP, Filter::LinearMipmaps);
    let c2 = s.items.get_mut(&C2).unwrap();
    c2.commands = rect_of(MIP, false);
    c2.texture_filter = Filter::LinearMipmaps;
    let mut a = applier();
    a.set_canvas2d(Some(&trilinear()));
    let record = [
        1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
    ];
    a.set_overrides(&[P], &record).unwrap();
    for d in [scene_delta(&s), TxDelta::default(), TxDelta::default()] {
        step(&mut a, &s, &d, &store);
    }
    assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
    executed(&mut a);
    assert_eq!(ordered(&a), []);
    a.settle_levels(&store);
    let set = a.surfaces.as_ref().unwrap();
    let baked: Vec<_> = set.passes().collect();
    assert_eq!(baked.len(), 1);
    assert!(baked[0].1 && baked[0].0.draws.iter().all(marked));
}

/// [`nested`] with viewport 6 a `once` viewport, its first request not yet honoured.
fn once_child() -> (ResolvedState, PayloadStore) {
    let (mut s, store) = nested(Filter::LinearMipmaps, ViewportClear::Always);
    let six = s.viewports.get_mut(&6).unwrap();
    (six.update, six.once_seq) = (ViewportUpdate::Once, 1);
    (s, store)
}

#[test]
fn new_contents_do_not_redraw_a_viewport_that_is_not_due() {
    let (mut s, mut store) = once_child();
    let mut a = drawn(&s, &store, Some(&trilinear()), None);
    a.settle_levels(&store);
    executed(&mut a);
    // New contents with a chain under the same id; `once_seq` does not move.
    image_of(&mut s, &mut store, MIP, true, 99);
    let delta = TxDelta {
        textures_upserted: vec![MIP],
        ..TxDelta::default()
    };
    step(&mut a, &s, &delta, &store);
    assert_eq!(ordered(&a), []);
    a.settle_levels(&store);
    assert!(a.list.texture_levels.contains_key(&(MIP as u32)));
    assert_eq!(ordered(&a), [], "viewport 6 keeps its old picture");
    executed(&mut a);
    s.viewports.get_mut(&6).unwrap().once_seq = 2;
    step(&mut a, &s, &TxDelta::default(), &store);
    assert_eq!(ordered(&a), [(6, true), (5, true)]);
}

#[test]
fn late_levels_of_the_same_contents_redraw_a_once_viewport_already_honoured() {
    let (s, store) = once_child();
    let mut a = drawn(&s, &store, Some(&trilinear()), None);
    executed(&mut a);
    step(&mut a, &s, &TxDelta::default(), &store);
    assert_eq!(ordered(&a), []);
    a.settle_levels(&store);
    assert_eq!(ordered(&a), [(6, true), (5, true)]);
}

/// Viewport 5 comes before viewport 6, which it samples, in Godot's order: the draw with the late
/// levels runs 5 while 6 still holds its level 0 picture.
#[test]
fn a_surface_that_read_one_before_its_levels_drew_renders_again() {
    let (mut s, store) = nested(Filter::LinearMipmaps, ViewportClear::Always);
    s.viewports.get_mut(&6).unwrap().parent = Some(0);
    let mut a = drawn(&s, &store, Some(&trilinear()), None);
    for _ in 0..2 {
        executed(&mut a);
        step(&mut a, &s, &TxDelta::default(), &store);
    }
    assert_eq!(ordered(&a), [], "both have settled");
    a.settle_levels(&store);
    assert_eq!(ordered(&a), [(5, true), (6, true)]);
    executed(&mut a);
    step(&mut a, &s, &TxDelta::default(), &store);
    assert_eq!(ordered(&a), [(5, true)]);
    executed(&mut a);
    step(&mut a, &s, &TxDelta::default(), &store);
    assert_eq!(ordered(&a), []);
}
