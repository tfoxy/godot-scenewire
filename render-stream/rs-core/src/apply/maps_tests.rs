//! A canvas texture's specular map and shading in the applier (maps.rs): the binding slot each
//! draw takes, what it holds, which changes reach it, and the textures the maps name.

use std::sync::Arc;

use super::lower::TexRef;
use super::override_tests::{applier, base, full_delta, C1, C2, P, Q};
use super::programs::{ProgramEntry, ProgramInfo};
use super::static_cache::StaticState;
use super::*;
use crate::state::*;
use gsw_canvas_draw_list::{Draw, UniformValue, BUILTIN_PROGRAM, WHITE_TEXTURE};

const MAP_CODE: Hash = Hash([0x61; 32]);
const PLAIN_CODE: Hash = Hash([0x62; 32]);
/// The reading material and the one whose program reads no maps.
const MAPPED: Id = 40;
const PLAIN: Id = 42;
const DIFFUSE: Id = 10;
const MAP_A: Id = 20;
const MAP_B: Id = 21;
const PROXY: Id = 30;
const CT_A: Id = 200;
const CT_B: Id = 201;
/// Specular colour and shininess, and what a shader reads of them: each truncated to 8 bits.
const SHADING: [f32; 4] = [0.5, 0.2, 1.0, 0.999];
const PACKED: [f32; 4] = [127.0 / 255.0, 51.0 / 255.0, 1.0, 254.0 / 255.0];
const ONE: [f32; 4] = [1.0; 4];

pub(super) fn info(program: u32, maps: bool) -> ProgramInfo {
    ProgramInfo {
        program,
        blend: BlendMode::Mix,
        light: LightMode::Normal,
        uniforms: Vec::new(),
        samplers: Vec::new(),
        screen: None,
        vertex: false,
        time: false,
        maps,
        vertex_moves: true,
        alpha: None,
    }
}

pub(super) fn material(s: &mut ResolvedState, id: Id, hash: Hash) {
    s.shaders.insert(
        id + 1,
        Shader {
            id: id + 1,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            mode: Some(ShaderMode::CanvasItem),
            source: Some(ShaderSource::Payload),
            hash: Some(hash),
            payload_bytes: 64,
            builtin: None,
            process: None,
            uses: Vec::new(),
            default_textures: Vec::new(),
        },
    );
    s.materials.insert(
        id,
        Material {
            id,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            shader: Some(id + 1),
            params: Vec::new(),
        },
    );
}

pub(super) fn entry(id: Id, kind: TextureKind) -> Texture {
    Texture {
        id,
        origin: Origin::Created,
        adopted_content: None,
        kind,
        status: EntryStatus::Ok,
        reason: None,
        version: 1,
        hash: None,
        format: None,
        source_format: None,
        width: 0,
        height: 0,
        mipmaps: false,
        payload_bytes: 0,
        variants: Vec::new(),
        pending: Default::default(),
        size_override: None,
        viewport: None,
        target: None,
        canvas: None,
    }
}

/// A 4x2 image.
pub(super) fn image(s: &mut ResolvedState, store: &mut PayloadStore, id: Id) {
    let hash = Hash([id as u8; 32]);
    s.textures.insert(
        id,
        Texture {
            hash: Some(hash),
            format: Some("RGBA8".into()),
            width: 4,
            height: 2,
            payload_bytes: 32,
            ..entry(id, TextureKind::Image)
        },
    );
    store.textures.insert(
        hash,
        payloads::TexturePixels {
            width: 4,
            height: 2,
            rgba: vec![id as u8; 32].into(),
            format: "RGBA8".into(),
            mipmaps: false,
            data_len: 32,
            encoded_len: 0,
            refetchable: false,
            released: false,
            level0_bytes: 32,
            lower: Default::default(),
            compressed: None,
            half: None,
            floats: None,
            opacity: None,
        },
    );
}

pub(super) fn canvas_texture(
    s: &mut ResolvedState,
    id: Id,
    diffuse: Option<Id>,
    specular: Option<Id>,
    shading: [f32; 4],
) {
    let version = s.textures.get(&id).map_or(1, |t| t.version + 1);
    s.textures.insert(
        id,
        Texture {
            version,
            canvas: Some(CanvasTexture {
                diffuse,
                filter: Filter::Default,
                repeat: Repeat::Default,
                maps: Some(CanvasMaps {
                    normal: None,
                    specular,
                    specular_shininess: shading,
                }),
            }),
            ..entry(id, TextureKind::Canvas)
        },
    );
}

pub(super) fn rect_of(tex: Id, tile: bool) -> Commands {
    Commands {
        list: vec![Command::TextureRect {
            tex: Some(tex),
            tile,
            transpose: false,
            rect: [0.0, 0.0, 16.0, 8.0],
            modulate: [1.0; 4],
        }],
        ..Commands::default()
    }
}

/// `base()` with C1, C2 and Q drawing `textures` in that order with the reading material: CT_A has
/// MAP_A and [`SHADING`], CT_B has MAP_B and the default shading.
fn scene(textures: [Id; 3]) -> (ResolvedState, PayloadStore) {
    let mut s = base();
    let mut store = PayloadStore::default();
    s.items.get_mut(&override_tests::G).unwrap().commands.list.clear();
    for id in [DIFFUSE, MAP_A, MAP_B] {
        image(&mut s, &mut store, id);
    }
    canvas_texture(&mut s, CT_A, Some(DIFFUSE), Some(MAP_A), SHADING);
    canvas_texture(&mut s, CT_B, Some(DIFFUSE), Some(MAP_B), ONE);
    material(&mut s, MAPPED, MAP_CODE);
    material(&mut s, PLAIN, PLAIN_CODE);
    for (id, tex) in [C1, C2, Q].into_iter().zip(textures) {
        let item = s.items.get_mut(&id).unwrap();
        item.commands = rect_of(tex, false);
        item.material = Some(MAPPED);
    }
    (s, store)
}

pub(super) fn scene_delta(s: &ResolvedState) -> TxDelta {
    TxDelta {
        shaders_upserted: s.shaders.keys().copied().collect(),
        materials_upserted: s.materials.keys().copied().collect(),
        textures_upserted: s.textures.keys().copied().collect(),
        ..full_delta(s)
    }
}

pub(super) fn step(a: &mut Applier, s: &ResolvedState, d: &TxDelta, store: &PayloadStore) {
    a.list.consumed();
    if let Some(set) = a.surfaces.as_mut() {
        set.consumed();
    }
    a.prepare(s, d);
    a.apply(s, d, store);
}

/// A transaction that upserts `textures` and nothing else.
pub(super) fn textures_tx(s: &mut ResolvedState, textures: &[Id]) -> TxDelta {
    s.seq += 1;
    TxDelta {
        seq: s.seq,
        textures_upserted: textures.to_vec(),
        ..TxDelta::default()
    }
}

fn items_tx(s: &mut ResolvedState, items: &[Id]) -> TxDelta {
    s.seq += 1;
    for id in items {
        s.items.get_mut(id).unwrap().content_version += 1;
    }
    TxDelta {
        seq: s.seq,
        items_upserted: items.to_vec(),
        items_commands: items.to_vec(),
        ..TxDelta::default()
    }
}

/// An applier holding `s`, with the reading and the plain program registered. The second, empty
/// step ends the refresh the first apply leaves pending.
fn drawn(s: &ResolvedState, store: &PayloadStore) -> Applier {
    let mut a = applier();
    a.set_program(MAP_CODE, ProgramEntry::Ready(info(7, true)));
    a.set_program(PLAIN_CODE, ProgramEntry::Ready(info(8, false)));
    step(&mut a, s, &scene_delta(s), store);
    step(&mut a, s, &TxDelta::default(), store);
    a
}

/// What a draw's maps are: the map sampler's texture and the shading; `None` without map inputs.
fn maps_of(list: &gsw_canvas_draw_list::DrawList, draw: &Draw) -> Option<(Id, [f32; 4])> {
    if draw.program == BUILTIN_PROGRAM {
        return None;
    }
    let binding = &list.bindings[draw.program as usize - 1];
    let map = binding
        .samplers
        .iter()
        .find(|s| &*s.name == maps::SPECULAR_MAP)?;
    let shading = binding
        .uniforms
        .iter()
        .find(|u| &*u.name == maps::SPECULAR_SHININESS)
        .expect("a map comes with its shading");
    let UniformValue::Float(v) = &shading.value else {
        panic!("the shading is a vec4")
    };
    Some((map.texture as Id, [v[0], v[1], v[2], v[3]]))
}

fn all_maps(list: &gsw_canvas_draw_list::DrawList) -> Vec<Option<(Id, [f32; 4])>> {
    list.draws.iter().map(|d| maps_of(list, d)).collect()
}

fn programs_of(a: &Applier) -> Vec<u32> {
    a.list.draws.iter().map(|d| d.program).collect()
}

/// The map slots the applier holds.
fn map_slots(a: &Applier) -> usize {
    a.binding_keys
        .iter()
        .filter(|k| k.is_some_and(|k| k.map.is_some()))
        .count()
}

fn slot_of(a: &Applier, canvas_texture: Id) -> u32 {
    a.binding_keys
        .iter()
        .position(|k| k.is_some_and(|k| k.map.is_some_and(|(id, _)| id == canvas_texture)))
        .expect("the canvas texture has a slot") as u32
}

#[test]
fn draws_take_their_canvas_textures_map_and_shading_or_godots_defaults() {
    // C1 has a map and a shading, C2 a canvas texture without either, Q a plain image.
    let (mut s, store) = scene([CT_A, CT_B, DIFFUSE]);
    canvas_texture(&mut s, CT_B, Some(DIFFUSE), None, ONE);
    let a = drawn(&s, &store);
    assert_eq!(
        all_maps(&a.list),
        vec![
            Some((MAP_A, PACKED)),
            Some((WHITE_TEXTURE, ONE)),
            Some((WHITE_TEXTURE, ONE)),
        ]
    );
    assert!(a.list.draws.iter().all(|d| d.texture as Id == DIFFUSE));
    // The plain image's draw takes the item's own slot, the others one each.
    assert_eq!(map_slots(&a), 2);
    assert_eq!(a.list.merged_draw_count(), 3);
    assert!(a.texture_named(MAP_A) && a.resident.contains_key(&MAP_A));
    assert!(!a.texture_named(MAP_B) && !a.resident.contains_key(&MAP_B));
}

#[test]
fn two_maps_of_one_material_stay_apart_and_one_canvas_texture_merges() {
    let (s, store) = scene([CT_A, CT_B, CT_B]);
    let a = drawn(&s, &store);
    assert_eq!(
        all_maps(&a.list),
        vec![Some((MAP_A, PACKED)), Some((MAP_B, ONE)), Some((MAP_B, ONE))]
    );
    let programs = programs_of(&a);
    assert_ne!(programs[0], programs[1]);
    assert_eq!(programs[1], programs[2]);
    assert_eq!(a.list.merged_draw_count(), 2);
}

#[test]
fn a_program_that_reads_no_maps_keeps_its_slot_its_merging_and_its_textures() {
    let (mut s, store) = scene([CT_A, CT_B, CT_A]);
    for id in [C1, C2, Q] {
        s.items.get_mut(&id).unwrap().material = Some(PLAIN);
    }
    let a = drawn(&s, &store);
    assert_eq!(map_slots(&a), 0);
    assert_eq!(a.list.merged_draw_count(), 1);
    let binding = &a.list.bindings[a.list.draws[0].program as usize - 1];
    assert!(binding.samplers.is_empty() && binding.uniforms.is_empty());
    for map in [MAP_A, MAP_B] {
        assert!(!a.texture_named(map) && !a.resident.contains_key(&map));
    }
}

#[test]
fn the_maps_of_a_program_not_registered_yet_are_fetched() {
    let (s, _) = scene([CT_A, CT_B, DIFFUSE]);
    let mut a = applier();
    let store = PayloadStore::default();
    a.prepare(&s, &scene_delta(&s));
    let mut needed = Vec::new();
    a.needed(&s, &scene_delta(&s), &store, &mut needed);
    for id in [MAP_A, MAP_B] {
        assert!(needed.contains(&Hash([id as u8; 32])), "map {id}");
    }
    // Registered as reading none, a fresh applier does not ask.
    let mut a = applier();
    a.set_program(MAP_CODE, ProgramEntry::Ready(info(7, false)));
    a.prepare(&s, &scene_delta(&s));
    a.needed(&s, &scene_delta(&s), &store, &mut needed);
    assert!(!needed.contains(&Hash([MAP_A as u8; 32])));
}

#[test]
fn a_shading_alone_reaches_a_white_draw_and_leaves_again() {
    let (mut s, store) = scene([CT_A, CT_A, CT_A]);
    canvas_texture(&mut s, CT_A, None, None, ONE);
    let mut a = drawn(&s, &store);
    let none = Some((WHITE_TEXTURE, ONE));
    assert_eq!(all_maps(&a.list), vec![none; 3]);
    let before = map_slots(&a);

    // Only the canvas texture changes: the cached lowering has to follow.
    canvas_texture(&mut s, CT_A, None, None, SHADING);
    let d = textures_tx(&mut s, &[CT_A]);
    step(&mut a, &s, &d, &store);
    assert_eq!(all_maps(&a.list), vec![Some((WHITE_TEXTURE, PACKED)); 3]);
    assert_eq!(map_slots(&a), 1);

    canvas_texture(&mut s, CT_A, None, None, ONE);
    let d = textures_tx(&mut s, &[CT_A]);
    step(&mut a, &s, &d, &store);
    assert_eq!(all_maps(&a.list), vec![none; 3]);
    assert_eq!(map_slots(&a), before);
}

#[test]
fn a_null_diffuse_still_samples_its_map() {
    let (mut s, store) = scene([CT_A, CT_A, CT_A]);
    canvas_texture(&mut s, CT_A, None, Some(MAP_A), ONE);
    let a = drawn(&s, &store);
    assert_eq!(all_maps(&a.list), vec![Some((MAP_A, ONE)); 3]);
    assert!(a.list.draws.iter().all(|d| d.texture == WHITE_TEXTURE));
    assert!(a.resident.contains_key(&MAP_A));
}

#[test]
fn a_map_through_a_proxy_samples_the_target_and_follows_it() {
    let (mut s, store) = scene([CT_A, CT_A, CT_A]);
    s.textures.insert(
        PROXY,
        Texture {
            target: Some(MAP_A),
            ..entry(PROXY, TextureKind::Proxy)
        },
    );
    canvas_texture(&mut s, CT_A, Some(DIFFUSE), Some(PROXY), ONE);
    let mut a = drawn(&s, &store);
    assert_eq!(all_maps(&a.list), vec![Some((MAP_A, ONE)); 3]);
    assert!(a.resident.contains_key(&MAP_A));

    s.textures.get_mut(&PROXY).unwrap().target = Some(MAP_B);
    s.textures.get_mut(&PROXY).unwrap().version += 1;
    let d = textures_tx(&mut s, &[PROXY]);
    step(&mut a, &s, &d, &store);
    assert_eq!(all_maps(&a.list), vec![Some((MAP_B, ONE)); 3]);
    assert!(a.resident.contains_key(&MAP_B));
}

#[test]
fn a_map_of_a_viewports_picture_orders_and_samples_the_surface() {
    // Viewport 5 (from the surface tests) draws canvas 2; its picture (texture 100) is only a
    // map of the canvas texture that root item 10 draws.
    let mut s = surface_tests::scene();
    let mut store = PayloadStore::default();
    image(&mut s, &mut store, DIFFUSE);
    canvas_texture(&mut s, CT_A, Some(DIFFUSE), Some(100), ONE);
    material(&mut s, MAPPED, MAP_CODE);
    let item = s.items.get_mut(&10).unwrap();
    item.commands = rect_of(CT_A, false);
    item.material = Some(MAPPED);
    let mut a = applier();
    a.set_program(MAP_CODE, ProgramEntry::Ready(info(7, true)));
    step(&mut a, &s, &scene_delta(&s), &store);
    assert_eq!(all_maps(&a.list), vec![Some((100, ONE))]);
    let rendered: Vec<u32> = a
        .surfaces
        .as_ref()
        .unwrap()
        .passes()
        .map(|(l, _)| l.target.surface)
        .collect();
    assert_eq!(rendered, vec![5]);
}

#[test]
fn a_region_of_a_canvas_texture_takes_its_uvs_from_the_diffuse() {
    let (mut s, store) = scene([CT_A, DIFFUSE, DIFFUSE]);
    for id in [C1, C2] {
        let item = s.items.get_mut(&id).unwrap();
        let tex = if id == C1 { CT_A } else { DIFFUSE };
        item.commands.list = vec![Command::TextureRectRegion {
            tex: Some(tex),
            transpose: false,
            clip_uv: false,
            rect: [0.0, 0.0, 16.0, 8.0],
            src: [1.0, 1.0, 2.0, 1.0],
            modulate: [1.0; 4],
        }];
    }
    let a = drawn(&s, &store);
    let uvs = |draw: usize| {
        let d = &a.list.draws[draw];
        a.list.indices[d.first_index as usize..][..d.index_count as usize]
            .iter()
            .map(|&i| a.list.vertices[i as usize].uv)
            .collect::<Vec<_>>()
    };
    // The map is read at the diffuse's UVs: the region over the 4x2 diffuse.
    assert_eq!(uvs(0), uvs(1));
    assert!(uvs(0).contains(&[0.25, 0.5]) && uvs(0).contains(&[0.75, 1.0]));
    assert_eq!(maps_of(&a.list, &a.list.draws[0]), Some((MAP_A, PACKED)));
}

#[test]
fn every_filter_and_repeat_finds_its_slot_and_samples_the_map_as_the_diffuse() {
    let filters = [Filter::Default, Filter::Nearest, Filter::Linear];
    let repeats = [Repeat::Default, Repeat::Disabled, Repeat::Enabled, Repeat::Mirror];
    let (base_state, store) = scene([CT_A, CT_A, CT_A]);
    let mut samplers = std::collections::BTreeSet::new();
    for case in 0..(filters.len() * repeats.len()).pow(3) * 2 {
        let tile = case % 2 == 1;
        let mut left = case / 2;
        let mut pick = || {
            let c = left % (filters.len() * repeats.len());
            left /= filters.len() * repeats.len();
            (filters[c % filters.len()], repeats[c / filters.len()])
        };
        let [own, parent, texture] = [pick(), pick(), pick()];
        let mut s = base_state.clone();
        for (id, (filter, repeat)) in [(C1, own), (P, parent)] {
            let item = s.items.get_mut(&id).unwrap();
            item.texture_filter = filter;
            item.texture_repeat = repeat;
        }
        s.items.get_mut(&C1).unwrap().commands = rect_of(CT_A, tile);
        let canvas = s.textures.get_mut(&CT_A).unwrap().canvas.as_mut().unwrap();
        (canvas.filter, canvas.repeat) = texture;
        // A miss of the slot panics in assemble.
        let mut a = applier();
        a.set_program(MAP_CODE, ProgramEntry::Ready(info(7, true)));
        a.prepare(&s, &scene_delta(&s));
        a.apply(&s, &scene_delta(&s), &store);
        assert_eq!(a.list.draws.len(), 3, "case {case}");
        for draw in &a.list.draws {
            let binding = &a.list.bindings[draw.program as usize - 1];
            let map = binding.samplers.last().unwrap();
            assert_eq!(&*map.name, maps::SPECULAR_MAP);
            assert_eq!(map.texture as Id, MAP_A, "case {case}");
            assert_eq!(map.sampler, draw.sampler, "case {case}");
            samplers.insert(map.sampler);
        }
    }
    assert!(samplers.len() >= 6, "{samplers:?}");
}

#[test]
fn moved_items_reassemble_with_their_map_slots() {
    let (s, store) = scene([CT_A, CT_B, CT_A]);
    let mut a = drawn(&s, &store);
    let want = all_maps(&a.list);
    let record = [
        1., 0., 0., 1., 5., 0., 1., 1., 1., 1., 1., 0., 0., 0., 0., 0.,
    ];
    // Move and hide: each walks or reassembles without a transaction.
    a.set_overrides(&[P], &record).unwrap();
    a.refresh_overrides(&s, &store);
    assert_eq!(all_maps(&a.list), want);
    let mut hidden = record;
    hidden[10] = 0.0;
    a.set_overrides(&[P], &hidden).unwrap();
    a.refresh_overrides(&s, &store);
    assert_eq!(all_maps(&a.list), vec![Some((MAP_A, PACKED))]);
    a.set_overrides(&[P], &record).unwrap();
    a.refresh_overrides(&s, &store);
    assert_eq!(all_maps(&a.list), want);
}

#[test]
fn a_changed_or_removed_map_refreshes_only_the_slots_that_use_it() {
    let (mut s, store) = scene([CT_A, CT_B, CT_B]);
    let mut a = drawn(&s, &store);
    let slot = slot_of(&a, CT_A);

    canvas_texture(&mut s, CT_A, Some(DIFFUSE), Some(MAP_B), SHADING);
    let d = textures_tx(&mut s, &[CT_A]);
    step(&mut a, &s, &d, &store);
    assert_eq!(a.bindings_changed, vec![slot]);
    assert_eq!(all_maps(&a.list)[0], Some((MAP_B, PACKED)));

    // Only the shininess.
    canvas_texture(&mut s, CT_A, Some(DIFFUSE), Some(MAP_B), [0.5, 0.2, 1.0, 0.0]);
    let d = textures_tx(&mut s, &[CT_A]);
    step(&mut a, &s, &d, &store);
    assert_eq!(a.bindings_changed, vec![slot]);
    assert_eq!(
        all_maps(&a.list)[0],
        Some((MAP_B, [PACKED[0], PACKED[1], 1.0, 0.0]))
    );

    // A freed map: the wire nulls it.
    canvas_texture(&mut s, CT_A, Some(DIFFUSE), None, [0.5, 0.2, 1.0, 0.0]);
    let d = textures_tx(&mut s, &[CT_A]);
    step(&mut a, &s, &d, &store);
    assert_eq!(a.bindings_changed, vec![slot]);
    assert_eq!(all_maps(&a.list)[0].unwrap().0, WHITE_TEXTURE);
}

#[test]
fn map_slots_and_names_go_when_nothing_draws_them() {
    let (mut s, store) = scene([CT_A, CT_B, CT_B]);
    let mut a = drawn(&s, &store);
    assert_eq!(map_slots(&a), 2);
    let slot = slot_of(&a, CT_A);

    s.items.get_mut(&C1).unwrap().commands = rect_of(CT_B, false);
    let d = items_tx(&mut s, &[C1]);
    step(&mut a, &s, &d, &store);
    assert_eq!(map_slots(&a), 1);
    assert_eq!(a.binding_key(slot), None);
    assert!(a.bindings_changed.contains(&slot));
    assert_eq!(a.list.bindings[slot as usize].program, 0);

    for id in [C1, C2, Q] {
        s.items.get_mut(&id).unwrap().material = Some(PLAIN);
    }
    let d = items_tx(&mut s, &[C1, C2, Q]);
    step(&mut a, &s, &d, &store);
    assert_eq!(map_slots(&a), 0);
    assert!(!a.texture_named(MAP_B));
}

#[test]
fn a_static_cache_draws_its_maps_and_watches_their_images() {
    let (mut s, mut store) = scene([CT_A, CT_A, CT_B]);
    let mut a = applier();
    a.set_program(MAP_CODE, ProgramEntry::Ready(info(7, true)));
    let record = [
        1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
    ];
    a.set_overrides(&[P], &record).unwrap();
    // The maps of the passes a transaction and the two after it render: a bake's draws.
    let baked = |a: &mut Applier, s: &ResolvedState, d: &TxDelta, store: &PayloadStore| {
        let mut maps = Vec::new();
        for d in [d, &TxDelta::default(), &TxDelta::default()] {
            step(a, s, d, store);
            let passes = a.surfaces.iter().flat_map(|set| set.passes());
            maps.extend(passes.flat_map(|(list, _)| all_maps(list)));
        }
        (maps, a.static_cache.stats(P).unwrap().bakes)
    };
    let first = scene_delta(&s);
    let (maps, bakes) = baked(&mut a, &s, &first, &store);
    assert_eq!(maps, vec![Some((MAP_A, PACKED)); 2]);
    assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);

    // A member's property edit is held, as a canvas texture's diffuse swap is.
    canvas_texture(&mut s, CT_A, Some(DIFFUSE), Some(MAP_B), ONE);
    let d = textures_tx(&mut s, &[CT_A]);
    assert_eq!(baked(&mut a, &s, &d, &store), (vec![], bakes));
    assert!(a.invalidate_static(P));
    let (maps, bakes) = baked(&mut a, &s, &TxDelta::default(), &store);
    assert_eq!(maps, vec![Some((MAP_B, ONE)); 2]);

    // The map's own picture changes: the bake that samples it follows.
    let hash = Hash([99; 32]);
    let pixels = store.textures[&Hash([MAP_B as u8; 32])].clone();
    store.textures.insert(hash, pixels);
    let map = s.textures.get_mut(&MAP_B).unwrap();
    map.hash = Some(hash);
    map.version += 1;
    let d = textures_tx(&mut s, &[MAP_B]);
    assert_eq!(baked(&mut a, &s, &d, &store).1, bakes + 1);
}

#[test]
fn a_viewport_surface_takes_and_follows_its_draws_maps() {
    let mut s = surface_tests::scene();
    let mut store = PayloadStore::default();
    for id in [DIFFUSE, MAP_A, MAP_B] {
        image(&mut s, &mut store, id);
    }
    canvas_texture(&mut s, CT_A, Some(DIFFUSE), Some(MAP_A), SHADING);
    material(&mut s, MAPPED, MAP_CODE);
    let item = s.items.get_mut(&20).unwrap();
    item.commands = rect_of(CT_A, false);
    item.material = Some(MAPPED);
    let mut a = drawn(&s, &store);
    let inner = |a: &Applier| all_maps(&a.surfaces.as_ref().unwrap().applier(5).unwrap().list);
    assert_eq!(inner(&a), vec![Some((MAP_A, PACKED))]);

    canvas_texture(&mut s, CT_A, Some(DIFFUSE), Some(MAP_B), ONE);
    let d = textures_tx(&mut s, &[CT_A]);
    step(&mut a, &s, &d, &store);
    assert_eq!(inner(&a), vec![Some((MAP_B, ONE))]);
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 1);
    assert!(a.resident.contains_key(&MAP_B));
}

#[test]
fn a_draw_waits_for_its_map_under_a_hidden_loading_placeholder() {
    // MAP_A is deferred: C1 samples it and waits, C2 and Q draw.
    let (s, mut store) = scene([CT_A, CT_B, DIFFUSE]);
    let hash = Hash([MAP_A as u8; 32]);
    let arrived = store.textures.remove(&hash).unwrap();
    let mut a = applier();
    a.loading_placeholder = LoadingPlaceholder::None;
    a.set_program(MAP_CODE, ProgramEntry::Ready(info(7, true)));
    a.set_program(PLAIN_CODE, ProgramEntry::Ready(info(8, false)));
    a.defer(hash);
    step(&mut a, &s, &scene_delta(&s), &store);
    let others = vec![Some((MAP_B, ONE)), Some((WHITE_TEXTURE, ONE))];
    assert_eq!(all_maps(&a.list), others);
    a.list.consumed();
    store.textures.insert(hash, arrived);
    assert!(a.revisit(&s, &store));
    assert_eq!(
        all_maps(&a.list),
        [vec![Some((MAP_A, PACKED))], others].concat()
    );
}

/// The white diffuse of a canvas texture without one is 1x1: the command's source, flips and
/// transpose still say which part of the map is read (rasterizer_canvas_gles3.cpp).
#[test]
fn a_canvas_texture_without_a_diffuse_reads_its_map_by_the_commands_uvs() {
    // C1's UVs by vertex position, drawing `command` with the map.
    let uvs = |command: Command| {
        let (mut s, store) = scene([CT_A, CT_B, DIFFUSE]);
        canvas_texture(&mut s, CT_A, None, Some(MAP_A), SHADING);
        s.items.get_mut(&C1).unwrap().commands = Commands {
            list: vec![command],
            ..Commands::default()
        };
        let a = drawn(&s, &store);
        assert_eq!(a.list.draws[0].texture, WHITE_TEXTURE);
        assert_eq!(maps_of(&a.list, &a.list.draws[0]), Some((MAP_A, PACKED)));
        let mut uvs: Vec<([f32; 2], [f32; 2])> = a.items[&C1]
            .lowered
            .verts
            .iter()
            .map(|v| (v.pos, v.uv))
            .collect();
        uvs.sort_by(|a, b| a.partial_cmp(b).unwrap());
        uvs
    };
    let region = |src: [f32; 4], transpose: bool| Command::TextureRectRegion {
        tex: Some(CT_A),
        transpose,
        clip_uv: false,
        rect: [0.0, 0.0, 16.0, 8.0],
        src,
        modulate: [1.0; 4],
    };
    assert_eq!(
        uvs(region([0.0, 0.0, 0.5, 1.0], false)),
        [
            ([0.0, 0.0], [0.0, 0.0]),
            ([0.0, 8.0], [0.0, 1.0]),
            ([16.0, 0.0], [0.5, 0.0]),
            ([16.0, 8.0], [0.5, 1.0]),
        ],
        "region"
    );
    assert_eq!(
        uvs(region([0.0, 0.0, -0.5, 1.0], false)),
        [
            ([0.0, 0.0], [0.5, 0.0]),
            ([0.0, 8.0], [0.5, 1.0]),
            ([16.0, 0.0], [0.0, 0.0]),
            ([16.0, 8.0], [0.0, 1.0]),
        ],
        "flip"
    );
    assert_eq!(
        uvs(region([0.0, 0.0, 0.5, 1.0], true)),
        [
            ([0.0, 0.0], [0.0, 0.0]),
            ([0.0, 16.0], [0.5, 0.0]),
            ([8.0, 0.0], [0.0, 1.0]),
            ([8.0, 16.0], [0.5, 1.0]),
        ],
        "transpose"
    );
    assert_eq!(
        uvs(Command::TextureRect {
            tex: Some(CT_A),
            tile: true,
            transpose: false,
            rect: [0.0, 0.0, 16.0, 8.0],
            modulate: [1.0; 4],
        }),
        [
            ([0.0, 0.0], [0.0, 0.0]),
            ([0.0, 8.0], [0.0, 8.0]),
            ([16.0, 0.0], [16.0, 0.0]),
            ([16.0, 8.0], [16.0, 8.0]),
        ],
        "tiled"
    );
    assert_eq!(
        uvs(Command::NinePatch {
            tex: Some(CT_A),
            rect: [0.0, 0.0, 16.0, 8.0],
            source: [0.0, 0.0, 0.5, 1.0],
            margins: [0.0; 4],
            x_axis: Axis::Stretch,
            y_axis: Axis::Stretch,
            draw_center: true,
            modulate: [1.0; 4],
        }),
        [
            ([0.0, 0.0], [0.0, 0.0]),
            ([0.0, 8.0], [0.0, 1.0]),
            ([16.0, 0.0], [0.5, 0.0]),
            ([16.0, 8.0], [0.5, 1.0]),
        ],
        "nine-patch"
    );
}

/// The canvas texture's repeat overrides the batch's, which tiling only sets
/// (`_bind_canvas_texture`, rasterizer_canvas_gles3.cpp).
#[test]
fn a_tiled_rect_keeps_the_canvas_textures_own_repeat_for_its_diffuse_and_map() {
    // The wire sampler bits: clamp 0, repeat 2, mirror 4.
    for (repeat, bits) in [
        (Repeat::Mirror, 4),
        (Repeat::Disabled, 0),
        (Repeat::Enabled, 2),
        (Repeat::Default, 2),
    ] {
        let (mut s, store) = scene([CT_A, CT_B, DIFFUSE]);
        s.items.get_mut(&C1).unwrap().commands = rect_of(CT_A, true);
        let canvas = s.textures.get_mut(&CT_A).unwrap().canvas.as_mut().unwrap();
        (canvas.filter, canvas.repeat) = (Filter::Nearest, repeat);
        let a = drawn(&s, &store);
        let draw = &a.list.draws[0];
        assert_eq!(maps_of(&a.list, draw), Some((MAP_A, PACKED)));
        let binding = &a.list.bindings[draw.program as usize - 1];
        assert_eq!(draw.sampler, bits, "diffuse {repeat:?}");
        assert_eq!(binding.samplers[0].sampler, bits, "map {repeat:?}");
    }
    // A program that reads no maps draws as before: tiling repeats.
    let (mut s, store) = scene([CT_A, CT_B, DIFFUSE]);
    let item = s.items.get_mut(&C1).unwrap();
    item.commands = rect_of(CT_A, true);
    item.material = Some(PLAIN);
    let canvas = s.textures.get_mut(&CT_A).unwrap().canvas.as_mut().unwrap();
    (canvas.filter, canvas.repeat) = (Filter::Nearest, Repeat::Mirror);
    let a = drawn(&s, &store);
    assert_eq!(a.list.draws[0].sampler, 2);
}

/// C1's flip-book: frame A is what the captured command draws, frame B another canvas texture.
fn book() -> Arc<crate::flipbooks::Begin> {
    let frame = |texture| crate::flipbooks::Frame {
        texture,
        source: [0.0, 0.0, 4.0, 2.0],
        destination: [0.0, 0.0, 16.0, 8.0],
    };
    Arc::new(crate::flipbooks::Begin {
        id: 1,
        item: C1,
        command: 0,
        begin_us: 1000,
        fps: 10.,
        looping: true,
        frames: vec![frame(CT_A), frame(CT_B)],
    })
}

#[test]
fn a_map_only_a_flipbook_frame_reaches_is_fetched_before_the_frame_is_drawn() {
    for (material, proxy) in [(MAPPED, false), (MAPPED, true), (PLAIN, false)] {
        let case = format!("material {material}, proxy {proxy}");
        // Only C1 draws with a program that could read; nothing else names CT_B.
        let (mut s, mut store) = scene([CT_A, DIFFUSE, DIFFUSE]);
        for id in [C1, C2, Q] {
            s.items.get_mut(&id).unwrap().material = Some(material);
        }
        if proxy {
            s.textures.insert(
                PROXY,
                Texture {
                    target: Some(MAP_B),
                    ..entry(PROXY, TextureKind::Proxy)
                },
            );
            canvas_texture(&mut s, CT_B, Some(DIFFUSE), Some(PROXY), ONE);
        }
        let hash = Hash([MAP_B as u8; 32]);
        let pixels = store.textures.remove(&hash).unwrap();
        let begin = book();
        let delta = scene_delta(&s);
        let mut a = applier();
        a.set_program(MAP_CODE, ProgramEntry::Ready(info(7, true)));
        a.set_program(PLAIN_CODE, ProgramEntry::Ready(info(8, false)));
        a.prepare(&s, &delta);
        a.prepare_flipbooks(&s, std::iter::once(&begin));
        let mut needed = Vec::new();
        a.needed(&s, &delta, &store, &mut needed);
        assert!(!needed.contains(&hash), "{case}: the transaction does not wait");
        let required = needed.len();
        a.append_flipbook_payloads(&s, &store, &mut needed);
        if material == PLAIN {
            assert!(needed[required..].is_empty(), "{case}: no program reads maps");
        } else {
            assert_eq!(needed[required..], [hash], "{case}");
            a.defer_flipbook(hash);
        }
        a.apply(&s, &delta, &store);
        step(&mut a, &s, &TxDelta::default(), &store);
        assert!(a.flipbook_picture(&s, 101_000, 500., std::iter::once(&begin)));
        assert!(a.reapply(&s, &store));
        let drawn_tex = |a: &Applier| a.items[&C1].lowered.draws[0].tex;
        if material == PLAIN {
            assert_eq!(drawn_tex(&a), TexRef::Wire(CT_B), "{case}");
            continue;
        }
        assert_eq!(drawn_tex(&a), TexRef::Wire(CT_A), "{case}: the captured command");
        assert_eq!(maps_of(&a.list, &a.list.draws[0]), Some((MAP_A, PACKED)));

        store.textures.insert(hash, pixels);
        assert!(a.revisit(&s, &store), "{case}");
        assert_eq!(drawn_tex(&a), TexRef::Wire(CT_B), "{case}");
        assert_eq!(
            maps_of(&a.list, &a.list.draws[0]),
            Some((MAP_B, ONE)),
            "{case}"
        );
    }
}
