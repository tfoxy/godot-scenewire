//! Global shader parameters in the applier (globals.rs): which bindings, static bakes and surfaces
//! a changed global reaches, the typed refusal when the table does not supply one, the textures it
//! names, and the GL value of every declared type.

use super::override_tests::{applier, base, full_delta, C1, P, Q};
use super::programs::{GlobalType, ProgramEntry, ProgramInfo, SamplerDecl, UniformDecl};
use super::static_cache::StaticState;
use super::*;
use crate::state::*;
use gsw_canvas_draw_list::{UniformValue, BLACK_TEXTURE, BUILTIN_PROGRAM, WHITE_TEXTURE};

const READER_CODE: Hash = Hash([0x71; 32]);
const OTHER_CODE: Hash = Hash([0x72; 32]);
const READER: Id = 40;
const OTHER: Id = 42;
const REFUSED: &str = "shader-global-unavailable";

fn param(name: &str, ty: VariantType, value: ParamValue) -> Param {
    Param {
        name: name.into(),
        ty,
        value,
    }
}
fn float(name: &str, value: f64) -> Param {
    param(name, VariantType::Float, ParamValue::Scalar(value))
}
fn uniform(name: &str, global: Option<GlobalType>) -> UniformDecl {
    let ty = global.unwrap_or(GlobalType::Float);
    UniformDecl {
        name: name.into(),
        glsl_name: None,
        kind: ty.kind(),
        components: ty.components(),
        array: None,
        instance: false,
        unset: vec![0.0; ty.components() as usize],
        global,
    }
}
fn sampler(name: &str, default: u32) -> SamplerDecl {
    SamplerDecl {
        name: name.into(),
        glsl_name: None,
        linear: None,
        repeat: None,
        mipmaps: false,
        anisotropic: false,
        default,
        global: true,
    }
}
fn info(program: u32, uniforms: Vec<UniformDecl>, samplers: Vec<SamplerDecl>) -> ProgramInfo {
    ProgramInfo {
        program,
        blend: BlendMode::Mix,
        light: LightMode::Normal,
        uniforms,
        samplers,
        screen: None,
        vertex: false,
        time: false,
        maps: false,
        vertex_moves: true,
        alpha: None,
    }
}
/// The reader: one global float.
fn reader() -> ProgramInfo {
    info(
        7,
        vec![uniform("g_level", Some(GlobalType::Float))],
        Vec::new(),
    )
}
/// The non-reader: one material float.
fn other() -> ProgramInfo {
    info(8, vec![uniform("level", None)], Vec::new())
}

/// Shader `id + 1` of code `hash` and the material `id` that draws with it.
fn material(s: &mut ResolvedState, id: Id, hash: Hash, uses: Vec<ShaderUse>, params: Vec<Param>) {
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
            uses,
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
            params,
        },
    );
}

/// `base()` with C1 drawing with the reader and Q with the non-reader; G draws nothing, so P can
/// be cached.
fn scene() -> ResolvedState {
    let mut s = base();
    s.items.get_mut(&override_tests::G).unwrap().commands.list.clear();
    material(
        &mut s,
        READER,
        READER_CODE,
        vec![ShaderUse::GlobalUniform],
        Vec::new(),
    );
    material(&mut s, OTHER, OTHER_CODE, Vec::new(), vec![float("level", 0.5)]);
    s.items.get_mut(&C1).unwrap().material = Some(READER);
    s.items.get_mut(&Q).unwrap().material = Some(OTHER);
    s.globals = vec![float("g_level", 0.25)];
    s
}

fn scene_delta(s: &ResolvedState) -> TxDelta {
    TxDelta {
        shaders_upserted: s.shaders.keys().copied().collect(),
        materials_upserted: s.materials.keys().copied().collect(),
        textures_upserted: s.textures.keys().copied().collect(),
        ..full_delta(s)
    }
}

/// A transaction that changes the globals table and nothing else.
fn set_globals(s: &mut ResolvedState, globals: Vec<Param>) -> TxDelta {
    s.seq += 1;
    s.globals = globals;
    TxDelta {
        seq: s.seq,
        ..TxDelta::default()
    }
}

fn step(a: &mut Applier, s: &ResolvedState, d: &TxDelta, store: &PayloadStore) {
    a.list.consumed();
    if let Some(set) = a.surfaces.as_mut() {
        set.consumed();
    }
    a.prepare(s, d);
    a.apply(s, d, store);
}

/// An applier holding `s`, with the two programs registered.
fn drawn(s: &ResolvedState, store: &PayloadStore, programs: [ProgramInfo; 2]) -> Applier {
    let mut a = applier();
    let [first, second] = programs;
    a.set_program(READER_CODE, ProgramEntry::Ready(first));
    a.set_program(OTHER_CODE, ProgramEntry::Ready(second));
    a.prepare(s, &scene_delta(s));
    a.apply(s, &scene_delta(s), store);
    a
}

fn slot(a: &Applier, material: Id) -> usize {
    a.binding_keys
        .iter()
        .position(|k| k.is_some_and(|k| k.material == material))
        .expect("the material has a binding")
}
fn value<'a>(a: &'a Applier, material: Id, name: &str) -> &'a UniformValue {
    &a.list.bindings[slot(a, material)]
        .uniforms
        .iter()
        .find(|u| &*u.name == name)
        .unwrap()
        .value
}
fn level(x: f32) -> UniformValue {
    UniformValue::Float(vec![x])
}
/// The programs the root list's draws run: 0 is the builtin one.
fn drawn_programs(a: &Applier) -> Vec<u32> {
    a.list
        .draws
        .iter()
        .map(|d| match d.program {
            BUILTIN_PROGRAM => 0,
            slot => a.list.bindings[slot as usize - 1].program,
        })
        .collect()
}

#[test]
fn a_global_only_transaction_refreshes_its_readers_bindings_and_no_other() {
    let mut s = scene();
    let store = PayloadStore::default();
    let mut a = drawn(&s, &store, [reader(), other()]);
    // The first apply leaves a full refresh pending for the programs registered before it.
    step(&mut a, &s, &TxDelta::default(), &store);
    assert_eq!(value(&a, READER, "g_level"), &level(0.25));
    assert_eq!(value(&a, OTHER, "level"), &level(0.5));
    let reader_slot = slot(&a, READER) as u32;

    let d = set_globals(&mut s, vec![float("g_level", 0.75)]);
    // A sentinel the delta does not name: only a recompute of the non-reader would pick it up.
    s.materials.get_mut(&OTHER).unwrap().params = vec![float("level", 9.0)];
    step(&mut a, &s, &d, &store);
    assert_eq!(value(&a, READER, "g_level"), &level(0.75));
    assert_eq!(value(&a, OTHER, "level"), &level(0.5));
    assert_eq!(a.bindings_changed, vec![reader_slot]);
    assert!(!a.list.dirty.is_clean(), "the list is to be drawn again");

    // The same table again: nothing is refreshed and nothing is to draw.
    let d = set_globals(&mut s, vec![float("g_level", 0.75)]);
    step(&mut a, &s, &d, &store);
    assert!(a.bindings_changed.is_empty());
    assert!(a.list.dirty.is_clean());

    // A global no program declares.
    let d = set_globals(&mut s, vec![float("g_level", 0.75), float("unread", 1.0)]);
    step(&mut a, &s, &d, &store);
    assert!(a.bindings_changed.is_empty());
    assert!(a.list.dirty.is_clean());
}

#[test]
fn a_global_re_bakes_the_static_cache_that_reads_it_and_no_other() {
    // P is cached; its C1 draws with the reader, then with the non-reader.
    for (cached, rebakes) in [(READER, 1), (OTHER, 0)] {
        let mut s = scene();
        if cached == OTHER {
            s.items.get_mut(&C1).unwrap().material = Some(OTHER);
            s.items.get_mut(&Q).unwrap().material = Some(READER);
        }
        let store = PayloadStore::default();
        let mut a = applier();
        a.set_program(READER_CODE, ProgramEntry::Ready(reader()));
        a.set_program(OTHER_CODE, ProgramEntry::Ready(other()));
        let record = [
            1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
        ];
        a.set_overrides(&[P], &record).unwrap();
        a.prepare(&s, &scene_delta(&s));
        a.apply(&s, &scene_delta(&s), &store);
        step(&mut a, &s, &TxDelta::default(), &store);
        let stats = a.static_cache.stats(P).unwrap();
        assert_eq!(stats.state, StaticState::Baked);
        let bakes = stats.bakes;

        let d = set_globals(&mut s, vec![float("g_level", 0.75)]);
        step(&mut a, &s, &d, &store);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, bakes + rebakes);
        assert_eq!(value(&a, READER, "g_level"), &level(0.75));
        // The same table again: it stays.
        let d = set_globals(&mut s, vec![float("g_level", 0.75)]);
        step(&mut a, &s, &d, &store);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, bakes + rebakes);
    }
}

#[test]
fn a_global_re_renders_the_surface_that_reads_it_and_no_other() {
    // Viewport 5 (from the surface tests) draws item 20; viewport 6 is its twin with item 30, and
    // root item 11 samples it.
    let mut s = surface_tests::scene();
    material(
        &mut s,
        READER,
        READER_CODE,
        vec![ShaderUse::GlobalUniform],
        Vec::new(),
    );
    material(&mut s, OTHER, OTHER_CODE, Vec::new(), vec![float("level", 0.5)]);
    let mut canvas = s.canvases[&2].clone();
    canvas.id = 3;
    canvas.items = vec![30];
    s.canvases.insert(3, canvas);
    let mut item = s.items[&20].clone();
    item.id = 30;
    item.parent = Some(Parent {
        kind: ParentKind::Canvas,
        id: 3,
    });
    item.material = Some(OTHER);
    s.items.insert(30, item);
    s.items.get_mut(&20).unwrap().material = Some(READER);
    let mut viewport = s.viewports[&5].clone();
    viewport.id = 6;
    viewport.active_seq = 6;
    viewport.canvases[0].canvas = 3;
    s.viewports.insert(6, viewport);
    let mut texture = s.textures[&100].clone();
    texture.id = 101;
    texture.viewport = Some(6);
    s.textures.insert(101, texture);
    let mut sampling = s.items[&10].clone();
    sampling.id = 11;
    let Command::TextureRect { tex, .. } = &mut sampling.commands.list[0] else {
        panic!("item 10 is a texture rect")
    };
    *tex = Some(101);
    s.items.insert(11, sampling);
    s.canvases.get_mut(&1).unwrap().items.push(11);
    s.globals = vec![float("g_level", 0.25)];

    let store = PayloadStore::default();
    let mut a = drawn(&s, &store, [reader(), other()]);
    let rendered = |a: &Applier| {
        let mut ids: Vec<u32> = a
            .surfaces
            .as_ref()
            .unwrap()
            .passes()
            .map(|(l, _)| l.target.surface)
            .collect();
        ids.sort_unstable();
        ids
    };
    assert_eq!(rendered(&a), vec![5, 6]);
    // The first apply leaves a full refresh pending, in the surfaces' appliers as in the root's.
    step(&mut a, &s, &TxDelta::default(), &store);
    let d = set_globals(&mut s, vec![float("g_level", 0.75)]);
    step(&mut a, &s, &d, &store);
    assert_eq!(rendered(&a), vec![5]);
    let set = a.surfaces.as_ref().unwrap();
    assert_eq!(set.stats.unchanged, 1);
    let bindings = &set.applier(5).unwrap().list.bindings;
    assert_eq!(bindings[0].uniforms[0].value, level(0.75));
}

#[test]
fn a_missing_or_misfit_global_makes_the_material_unsupported_until_it_returns() {
    for unusable in [
        Vec::new(),
        vec![param(
            "g_level",
            VariantType::Vector2,
            ParamValue::Flat(vec![1.0, 1.0]),
        )],
    ] {
        let mut s = scene();
        let store = PayloadStore::default();
        let mut a = drawn(&s, &store, [reader(), other()]);
        let supported = drawn_programs(&a);
        assert!(supported.contains(&7) && supported.contains(&8));
        assert!(!a.shortcut_totals.contains_key(REFUSED));

        let d = set_globals(&mut s, unusable);
        step(&mut a, &s, &d, &store);
        let without: Vec<u32> = supported
            .iter()
            .map(|p| if *p == 7 { 0 } else { *p })
            .collect();
        assert_eq!(drawn_programs(&a), without);
        assert!(a.shortcut_totals.contains_key(REFUSED));
        assert!(!a.shortcut_totals.contains_key("shader-unavailable-skipped"));

        let d = set_globals(&mut s, vec![float("g_level", 0.5)]);
        step(&mut a, &s, &d, &store);
        assert_eq!(drawn_programs(&a), supported);
        assert_eq!(value(&a, READER, "g_level"), &level(0.5));
    }
}

#[test]
fn a_program_registered_without_its_global_is_refused_and_draws_once_it_arrives() {
    let mut s = scene();
    s.globals.clear();
    let store = PayloadStore::default();
    let mut a = drawn(&s, &store, [reader(), other()]);
    assert!(!drawn_programs(&a).contains(&7));
    assert!(a.shortcut_totals.contains_key(REFUSED));
    let d = set_globals(&mut s, vec![float("g_level", 1.0)]);
    step(&mut a, &s, &d, &store);
    assert!(drawn_programs(&a).contains(&7));
}

#[test]
fn two_transactions_before_one_apply_keep_the_first_ones_global() {
    let mut s = scene();
    let store = PayloadStore::default();
    let mut a = drawn(&s, &store, [reader(), other()]);
    step(&mut a, &s, &TxDelta::default(), &store);
    a.list.consumed();
    let first = set_globals(&mut s, vec![float("g_level", 0.75)]);
    a.prepare(&s, &first);
    s.seq += 1;
    s.items.get_mut(&Q).unwrap().xform[4] += 1.0;
    let second = TxDelta {
        seq: s.seq,
        items_upserted: vec![Q],
        ..TxDelta::default()
    };
    a.prepare(&s, &second);
    a.apply(&s, &second, &store);
    assert_eq!(value(&a, READER, "g_level"), &level(0.75));
}

fn image(s: &mut ResolvedState, store: &mut PayloadStore, id: Id) {
    let byte = id as u8;
    s.textures.insert(
        id,
        Texture {
            id,
            origin: Origin::Created,
            adopted_content: None,
            kind: TextureKind::Image,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            hash: Some(Hash([byte; 32])),
            format: Some("RGBA8".into()),
            source_format: None,
            width: 2,
            height: 2,
            mipmaps: false,
            payload_bytes: 16,
            variants: Vec::new(),
            pending: Default::default(),
            size_override: None,
            viewport: None,
            target: None,
            canvas: None,
        },
    );
    store.textures.insert(
        Hash([byte; 32]),
        payloads::TexturePixels {
            width: 2,
            height: 2,
            rgba: vec![byte; 16].into(),
            format: "RGBA8".into(),
            mipmaps: false,
            data_len: 16,
            encoded_len: 0,
            refetchable: false,
            released: false,
            level0_bytes: 16,
            lower: Default::default(),
            compressed: None,
            half: None,
            floats: None,
            opacity: None,
        },
    );
}

#[test]
fn a_texture_only_a_global_names_is_fetched_kept_and_followed() {
    let tex = |id| param("g_map", VariantType::Rid, ParamValue::Tex(id));
    let mut s = scene();
    let mut store = PayloadStore::default();
    image(&mut s, &mut store, 30);
    image(&mut s, &mut store, 31);
    s.globals = vec![tex(30)];
    let mapped = info(7, Vec::new(), vec![sampler("g_map", BLACK_TEXTURE)]);
    let mut a = drawn(&s, &store, [mapped, other()]);
    let sampled = |a: &Applier| a.list.bindings[slot(a, READER)].samplers[0].texture;
    assert!(a.resident.contains_key(&30));
    assert!(!a.resident.contains_key(&31), "nothing names it yet");
    assert_eq!(sampled(&a), 30);

    let d = set_globals(&mut s, vec![tex(31)]);
    step(&mut a, &s, &d, &store);
    assert!(a.resident.contains_key(&31));
    assert!(a.resident.contains_key(&30), "a resident texture stays");
    assert_eq!(sampled(&a), 31);

    // No texture in the global: the hint's default, whatever the hint.
    let nil = param("g_map", VariantType::Nil, ParamValue::Nil);
    let d = set_globals(&mut s, vec![nil.clone()]);
    step(&mut a, &s, &d, &store);
    assert_eq!(sampled(&a), BLACK_TEXTURE);
    a.set_program(
        READER_CODE,
        ProgramEntry::Ready(info(7, Vec::new(), vec![sampler("g_map", WHITE_TEXTURE)])),
    );
    let d = set_globals(&mut s, vec![nil]);
    step(&mut a, &s, &d, &store);
    assert_eq!(sampled(&a), WHITE_TEXTURE);
}

#[test]
fn a_global_texture_is_not_named_while_no_shader_reads_globals() {
    let mut s = scene();
    let mut store = PayloadStore::default();
    image(&mut s, &mut store, 30);
    s.globals.push(param(
        "g_map",
        VariantType::Rid,
        ParamValue::Tex(30),
    ));
    s.items.get_mut(&C1).unwrap().material = None;
    let a = drawn(&s, &store, [reader(), other()]);
    assert!(!a.resident.contains_key(&30));
}

#[test]
fn every_declared_type_reaches_its_uniform() {
    use GlobalType as G;
    use VariantType as V;
    let flat = |v: &[f64]| ParamValue::Flat(v.to_vec());
    let scalar = ParamValue::Scalar;
    let ints = |v: &[i32]| UniformValue::Int(v.to_vec());
    let floats = |v: &[f32]| UniformValue::Float(v.to_vec());
    let big = 3_000_000_000_u32 as i32;
    let one_to = |n: u32| (1..=n).map(f64::from).collect::<Vec<_>>();
    let cases: Vec<(G, V, ParamValue, UniformValue)> = vec![
        (G::Bool, V::Bool, scalar(1.0), ints(&[1])),
        (G::BVec2, V::Int, scalar(2.0), ints(&[0, 1])),
        (G::BVec3, V::Int, scalar(5.0), ints(&[1, 0, 1])),
        (G::BVec4, V::Int, scalar(6.0), ints(&[0, 1, 1, 0])),
        (G::Int, V::Int, scalar(-7.0), ints(&[-7])),
        (G::IVec2, V::Vector2i, flat(&[1.0, -2.0]), ints(&[1, -2])),
        (
            G::IVec3,
            V::Vector3i,
            flat(&[3.0, 4.0, -5.0]),
            ints(&[3, 4, -5]),
        ),
        (
            G::IVec4,
            V::Vector4i,
            flat(&[6.0, 7.0, 8.0, 9.0]),
            ints(&[6, 7, 8, 9]),
        ),
        (
            G::IVec4,
            V::Rect2i,
            flat(&[9.0, 8.0, 7.0, 6.0]),
            ints(&[9, 8, 7, 6]),
        ),
        (G::UInt, V::Int, scalar(3_000_000_000.0), ints(&[big])),
        (
            G::UVec2,
            V::Vector2i,
            flat(&[11.0, 12.0]),
            ints(&[11, 12]),
        ),
        (
            G::UVec3,
            V::Vector3i,
            flat(&[13.0, 14.0, 15.0]),
            ints(&[13, 14, 15]),
        ),
        (
            G::UVec4,
            V::Vector4i,
            flat(&[16.0, 17.0, 18.0, 19.0]),
            ints(&[16, 17, 18, 19]),
        ),
        (G::Float, V::Float, scalar(1.5), floats(&[1.5])),
        (G::Vec2, V::Vector2, flat(&[1.0, 2.0]), floats(&[1.0, 2.0])),
        (
            G::Vec3,
            V::Vector3,
            flat(&[3.0, 4.0, 5.0]),
            floats(&[3.0, 4.0, 5.0]),
        ),
        (
            G::Vec4,
            V::Vector4,
            flat(&[1.0, 2.0, 3.0, 4.0]),
            floats(&[1.0, 2.0, 3.0, 4.0]),
        ),
        (
            G::Vec4,
            V::Color,
            flat(&[0.5, 0.25, 0.125, 1.0]),
            floats(&[0.5, 0.25, 0.125, 1.0]),
        ),
        (
            G::Vec4,
            V::Rect2,
            flat(&[4.0, 3.0, 2.0, 1.0]),
            floats(&[4.0, 3.0, 2.0, 1.0]),
        ),
        (
            G::Mat2,
            V::PackedFloat32Array,
            flat(&[1.0, 2.0, 3.0, 4.0]),
            floats(&[1.0, 2.0, 3.0, 4.0]),
        ),
        // A Basis is carried by rows.
        (
            G::Mat3,
            V::Basis,
            flat(&one_to(9)),
            floats(&[1.0, 4.0, 7.0, 2.0, 5.0, 8.0, 3.0, 6.0, 9.0]),
        ),
        // A Transform2D by columns x, y and the origin.
        (
            G::Mat3,
            V::Transform2d,
            flat(&one_to(6)),
            floats(&[1.0, 2.0, 0.0, 3.0, 4.0, 0.0, 5.0, 6.0, 1.0]),
        ),
        // A Projection by columns.
        (
            G::Mat4,
            V::Projection,
            flat(&one_to(16)),
            floats(&std::array::from_fn::<f32, 16, _>(|k| k as f32 + 1.0)),
        ),
        // A Transform3D: the basis by rows, then the origin.
        (
            G::Mat4,
            V::Transform3d,
            flat(&one_to(12)),
            floats(&[
                1.0, 4.0, 7.0, 0.0, 2.0, 5.0, 8.0, 0.0, 3.0, 6.0, 9.0, 0.0, 10.0, 11.0, 12.0, 1.0,
            ]),
        ),
    ];
    for (ty, wire, host, expected) in cases {
        let mut s = scene();
        s.globals = vec![param("g_value", wire, host)];
        let store = PayloadStore::default();
        let typed = info(7, vec![uniform("g_value", Some(ty))], Vec::new());
        let a = drawn(&s, &store, [typed, other()]);
        assert!(drawn_programs(&a).contains(&7), "{ty:?} from {wire:?}");
        assert_eq!(value(&a, READER, "g_value"), &expected, "{ty:?} from {wire:?}");
    }
}

#[test]
fn program_meta_takes_the_wider_types_only_for_globals() {
    let meta = |ty: &str, components: u32, global: bool| {
        format!(
            r#"{{"blend":"mix","lightMode":"normal","uniforms":[{{"name":"m","type":"{ty}","components":{components},"instance":false,"integer":false,"global":{global},"unset":[]}}],"samplers":[{{"name":"t","global":true}}]}}"#
        )
    };
    for (ty, components) in [("mat4", 16), ("mat3", 9), ("mat2", 4), ("uint", 1), ("bvec3", 3)] {
        let info = ProgramInfo::from_meta_json(1, &meta(ty, components, true)).unwrap();
        assert_eq!(info.uniforms[0].global, GlobalType::parse(ty), "{ty}");
        assert_eq!(info.uniforms[0].components, components);
        assert!(info.samplers[0].global);
        assert!(info.declares_globals());
        ProgramInfo::from_meta_json(1, &meta(ty, components, false)).unwrap_err();
    }
    ProgramInfo::from_meta_json(1, &meta("vec4", 16, true)).unwrap_err();
}

#[test]
fn a_global_alpha_of_zero_drops_the_draw_until_it_changes() {
    let code = "shader_type canvas_item;\nglobal uniform float g_level;\n\
                void fragment() { COLOR.a = g_level; }";
    let mut s = scene();
    s.globals = vec![float("g_level", 0.0)];
    let store = PayloadStore::default();
    let mut a = drawn(&s, &store, [reader().with_code(code), other()]);
    a.set_cover_noops(true);
    let d = set_globals(&mut s, vec![float("g_level", 0.0)]);
    step(&mut a, &s, &d, &store);
    assert_eq!(a.stats.noop_draws, 1);
    let d = set_globals(&mut s, vec![float("g_level", 1.0)]);
    step(&mut a, &s, &d, &store);
    assert_eq!(a.stats.noop_draws, 0);
    assert!(drawn_programs(&a).contains(&7));
    assert!(!a.list.dirty.is_clean());
}

/// The reader as the translator describes globals whose names the executor would skip.
#[test]
fn a_global_with_a_renderer_prefix_is_bound_under_the_modules_name() {
    let meta = r#"{"blend":"mix","lightMode":"normal","uniforms":[{"name":"u_gain","glslName":"GSW_GLOBAL_u_gain","type":"float","instance":false,"global":true,"components":1,"integer":false,"unset":[0]}],"samplers":[{"name":"gsw_image","glslName":"GSW_GLOBAL_gsw_image","filter":null,"repeat":null,"default":"black","global":true}]}"#;
    let code = "shader_type canvas_item;\nglobal uniform float u_gain;\n\
                global uniform sampler2D gsw_image;\n\
                void fragment() { COLOR = texture(gsw_image, UV); COLOR.a = u_gain; }";
    let reader = ProgramInfo::from_meta_json(7, meta).unwrap().with_code(code);
    let table = |gain| {
        vec![
            float("u_gain", gain),
            param("gsw_image", VariantType::Rid, ParamValue::Tex(30)),
        ]
    };
    let mut s = scene();
    let mut store = PayloadStore::default();
    image(&mut s, &mut store, 30);
    s.globals = table(1.0);
    let mut a = drawn(&s, &store, [reader, other()]);
    step(&mut a, &s, &TxDelta::default(), &store);
    assert_eq!(value(&a, READER, "GSW_GLOBAL_u_gain"), &level(1.0));
    let samplers = &a.list.bindings[slot(&a, READER)].samplers;
    assert_eq!(&*samplers[0].name, "GSW_GLOBAL_gsw_image");
    assert_eq!(samplers[0].texture, 30);
    // The table and the alpha proof go by the shader's own name.
    a.set_cover_noops(true);
    let d = set_globals(&mut s, table(0.0));
    step(&mut a, &s, &d, &store);
    assert_eq!(value(&a, READER, "GSW_GLOBAL_u_gain"), &level(0.0));
    assert_eq!(a.stats.noop_draws, 1);
}

/// The same for a material's own parameters, which arrive under the shader's name.
#[test]
fn a_material_parameter_with_a_renderer_prefix_is_bound_under_the_modules_name() {
    let meta = r#"{"blend":"mix","lightMode":"normal","uniforms":[{"name":"u_gain","glslName":"GSW_UNIFORM_u_gain","type":"float","instance":false,"components":1,"integer":false,"unset":[0]}],"samplers":[{"name":"gsw_image","glslName":"GSW_UNIFORM_gsw_image","filter":null,"repeat":null,"default":"black"}]}"#;
    let info = ProgramInfo::from_meta_json(8, meta).unwrap();
    let params = |gain| {
        vec![
            param("gsw_image", VariantType::Rid, ParamValue::Tex(30)),
            float("u_gain", gain),
        ]
    };
    let mut s = scene();
    let mut store = PayloadStore::default();
    image(&mut s, &mut store, 30);
    s.materials.get_mut(&OTHER).unwrap().params = params(0.5);
    let mut a = drawn(&s, &store, [reader(), info]);
    assert_eq!(value(&a, OTHER, "GSW_UNIFORM_u_gain"), &level(0.5));
    let samplers = &a.list.bindings[slot(&a, OTHER)].samplers;
    assert_eq!(&*samplers[0].name, "GSW_UNIFORM_gsw_image");
    assert_eq!(samplers[0].texture, 30);
    s.seq += 1;
    s.materials.get_mut(&OTHER).unwrap().params = params(0.75);
    let d = TxDelta {
        seq: s.seq,
        materials_upserted: vec![OTHER],
        ..TxDelta::default()
    };
    step(&mut a, &s, &d, &store);
    assert_eq!(value(&a, OTHER, "GSW_UNIFORM_u_gain"), &level(0.75));
}

/// The cull walk stops at a canvas child that uses its parent's material: it draws with its own.
#[test]
fn a_global_re_bakes_a_cache_whose_material_owner_is_a_canvas_child() {
    for use_parent in [false, true] {
        let mut s = scene();
        // P moves from under G onto the canvas itself.
        s.items.get_mut(&override_tests::G).unwrap().children.clear();
        s.canvases.get_mut(&override_tests::CANVAS).unwrap().items = vec![override_tests::G, P, Q];
        let p = s.items.get_mut(&P).unwrap();
        p.parent = Some(Parent {
            kind: ParentKind::Canvas,
            id: override_tests::CANVAS,
        });
        p.material = Some(READER);
        p.use_parent_material = use_parent;
        let c1 = s.items.get_mut(&C1).unwrap();
        c1.material = None;
        c1.use_parent_material = true;
        let store = PayloadStore::default();
        let mut a = applier();
        a.set_program(READER_CODE, ProgramEntry::Ready(reader()));
        a.set_program(OTHER_CODE, ProgramEntry::Ready(other()));
        let record = [
            1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
        ];
        a.set_overrides(&[P], &record).unwrap();
        a.prepare(&s, &scene_delta(&s));
        a.apply(&s, &scene_delta(&s), &store);
        step(&mut a, &s, &TxDelta::default(), &store);
        let stats = a.static_cache.stats(P).unwrap();
        assert_eq!(stats.state, StaticState::Baked);
        let bakes = stats.bakes;
        assert_eq!(value(&a, READER, "g_level"), &level(0.25), "C1 draws with the reader");

        let d = set_globals(&mut s, vec![float("g_level", 0.75)]);
        step(&mut a, &s, &d, &store);
        assert_eq!(
            a.static_cache.stats(P).unwrap().bakes,
            bakes + 1,
            "use_parent_material {use_parent}"
        );
    }
}

#[test]
fn lit_program_only_globals_follow_the_light_and_the_global_table() {
    let (mut s, mut store) = lighting_tests::scene();
    let mut a = lighting_tests::receiver(3);
    let globals = |level, id| {
        vec![
            float("g_level", level),
            param("g_map", VariantType::Rid, ParamValue::Tex(id)),
        ]
    };
    s.globals = globals(0.25, 30);
    image(&mut s, &mut store, 30);
    image(&mut s, &mut store, 31);
    material(
        &mut s,
        READER,
        READER_CODE,
        vec![ShaderUse::GlobalUniform],
        Vec::new(),
    );
    s.items.get_mut(&override_tests::Q).unwrap().material = Some(READER);
    a.set_program(READER_CODE, ProgramEntry::Ready(other()));
    step(&mut a, &s, &scene_delta(&s), &store);
    let mut lit = reader();
    lit.samplers.push(sampler("g_map", BLACK_TEXTURE));
    a.set_lit_program(READER_CODE, ProgramEntry::Ready(lit));
    assert!(a.revisit(&s, &store));
    let check = |a: &Applier, level, tex| {
        let b = &a.list.bindings[slot(a, READER)];
        assert_eq!(b.lit_program, 7);
        assert_eq!(b.program, 8);
        assert_eq!(b.uniforms.len(), 2);
        assert_eq!(b.uniforms[1].value, UniformValue::Float(vec![level]));
        assert_eq!(b.samplers[0].texture, tex);
    };
    check(&a, 0.25, 30);
    let d = set_globals(&mut s, globals(0.75, 31));
    step(&mut a, &s, &d, &store);
    check(&a, 0.75, 31);
    let id = *s.lights.keys().next().unwrap();
    let light = s.lights.get_mut(&id).unwrap();
    light.floats[4] += 800.;
    let d = TxDelta {
        lights_upserted: vec![id],
        ..TxDelta::default()
    };
    step(&mut a, &s, &d, &store);
    let b = &a.list.bindings[slot(&a, READER)];
    assert_eq!(b.lit_program, 0);
    assert_eq!(b.uniforms.len(), 1);
    assert!(b.samplers.is_empty());
    s.lights.get_mut(&id).unwrap().floats[4] -= 800.;
    step(&mut a, &s, &d, &store);
    check(&a, 0.75, 31);
}

#[test]
fn a_light_only_global_changes_only_a_cache_using_the_lit_variant() {
    for lit in [true, false] {
        let (mut s, store) = lighting_tests::scene();
        s.globals = vec![float("g_level", 0.25)];
        material(
            &mut s,
            READER,
            READER_CODE,
            vec![ShaderUse::GlobalUniform],
            Vec::new(),
        );
        let it = s.items.get_mut(&Q).unwrap();
        it.material = Some(READER);
        it.light_mask = u32::from(lit);
        let mut a = lighting_tests::receiver(3);
        static_cache_tests::cache(&mut a, &[Q]);
        a.set_program(READER_CODE, ProgramEntry::Ready(other()));
        a.set_lit_program(READER_CODE, ProgramEntry::Ready(reader()));
        step(&mut a, &s, &scene_delta(&s), &store);
        let before = a.static_cache.stats(Q).unwrap().bakes;
        assert_eq!(before, 1);
        let d = set_globals(&mut s, vec![float("g_level", 0.75)]);
        step(&mut a, &s, &d, &store);
        let after = a.static_cache.stats(Q).unwrap().bakes;
        assert_eq!(after - before, if lit { 1 } else { 0 });
    }
}

#[test]
fn once_surface_uses_held_globals_when_light_links() {
    let (mut s, mut store) = lighting_tests::surface_light_scene(2);
    let viewport = s.viewports.get_mut(&5).unwrap();
    viewport.update = ViewportUpdate::Once;
    viewport.once_seq = 1;
    let mut a = lighting_tests::receiver(3);
    let globals = |level, id| {
        vec![
            float("g_level", level),
            param("g_map", VariantType::Rid, ParamValue::Tex(id)),
        ]
    };
    s.globals = globals(0.25, 30);
    image(&mut s, &mut store, 30);
    image(&mut s, &mut store, 31);
    material(
        &mut s,
        READER,
        READER_CODE,
        vec![ShaderUse::GlobalUniform],
        vec![float("level", 0.5)],
    );
    s.items.get_mut(&20).unwrap().material = Some(READER);
    a.set_program(READER_CODE, ProgramEntry::Ready(other()));
    step(&mut a, &s, &maps_tests::scene_delta(&s), &store);
    let mut delta = set_globals(&mut s, globals(0.75, 31));
    s.materials.get_mut(&READER).unwrap().params = vec![float("level", 1.)];
    delta.materials_upserted.push(READER);
    step(&mut a, &s, &delta, &store);
    let mut lit = reader();
    lit.samplers.push(sampler("g_map", BLACK_TEXTURE));
    a.set_lit_program(READER_CODE, ProgramEntry::Ready(lit));
    assert!(a.revisit(&s, &store));
    let (l, _) = a.surfaces.as_ref().unwrap().passes().next().unwrap();
    let b = &l.bindings[(l.draws[0].program - 1) as usize];
    assert_eq!(b.lit_program, 7);
    assert_eq!(b.uniforms[0].value, UniformValue::Float(vec![0.5]));
    assert_eq!(b.uniforms[1].value, UniformValue::Float(vec![0.25]));
    assert_eq!(b.samplers[0].texture, 30);
}
