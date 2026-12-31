//! `canvas2d` global shader parameters, through the planner's operations.

use super::*;
use render_stream_core::apply::dynamic::DynamicMeshes;

const ON_ROOT: Parent = Parent {
    kind: ParentKind::Canvas,
    id: 1,
};

/// The operations these tests read. Every other one the sessions here emit is only skipped.
#[derive(Clone, PartialEq, Debug)]
pub(in crate::plan) enum Call {
    Add(String, u32, Vec<u8>),
    Set(String, Vec<u8>),
    Remove(String),
    ShaderCreate(u32),
    /// (shader RID word, code)
    Code(u32, String),
    /// (material RID word, shader RID word)
    Bind(u32, u32),
    Free(u32),
    TextureReplace(u32),
}

fn shader_rid(handle: u32) -> u32 {
    RidRef::Shader(handle).word()
}

const NO_RID: u32 = ops::KIND_NONE << 29;

fn decode(ops: &OpBuf) -> Vec<Call> {
    let w = &ops.words;
    let bytes = |at: usize| ops.arena[w[at] as usize..][..w[at + 1] as usize].to_vec();
    let text = |at: usize| String::from_utf8(bytes(at)).unwrap();
    let mut out = Vec::new();
    let mut i = 0;
    while i < w.len() {
        let op = w[i];
        let a = i + 1;
        let is = |o: Op| op == o as u32;
        let len = if is(Op::GlobalShaderAdd) {
            out.push(Call::Add(text(a), w[a + 2], bytes(a + 3)));
            5
        } else if is(Op::GlobalShaderSet) {
            out.push(Call::Set(text(a), bytes(a + 2)));
            4
        } else if is(Op::GlobalShaderRemove) {
            out.push(Call::Remove(text(a)));
            2
        } else if is(Op::ShaderCreate) {
            out.push(Call::ShaderCreate(shader_rid(w[a])));
            1
        } else if is(Op::ShaderSetCode) {
            out.push(Call::Code(w[a], text(a + 1)));
            3
        } else if is(Op::MaterialSetShader) {
            out.push(Call::Bind(w[a], w[a + 1]));
            2
        } else if is(Op::FreeRid) {
            out.push(Call::Free(w[a]));
            1
        } else if is(Op::TextureReplaceWithImage) {
            out.push(Call::TextureReplace(w[a]));
            // rid, u32 format, i64 width, i64 height, bool mipmaps, bytes
            9
        } else if is(Op::Texture2dCreate) {
            9
        } else if is(Op::SetDefaultClearColor) {
            4
        } else if is(Op::ViewportSetCanvasTransform) {
            7
        } else if is(Op::ViewportSetCanvasCullMask) {
            2
        } else if is(Op::MaterialCreate)
            || is(Op::CanvasItemCreate)
            || is(Op::ItemClear)
            || is(Op::ViewportSetDefaultFilter)
            || is(Op::ViewportSetDefaultRepeat)
        {
            1
        } else if is(Op::ItemSetParent)
            || is(Op::ItemSetMaterial)
            || is(Op::ItemSetVisible)
            || is(Op::ItemSetClip)
            || is(Op::ItemSetZRelative)
            || is(Op::ItemSetDrawBehindParent)
            || is(Op::ItemSetDefaultFilter)
            || is(Op::ItemSetDefaultRepeat)
            || is(Op::ItemSetUseParentMaterial)
            || is(Op::ItemSetUseIdentityTransform)
        {
            2
        } else if is(Op::ItemSetVisibilityLayer)
            || is(Op::ItemSetZIndex)
            || is(Op::ItemSetDrawIndex)
        {
            3
        } else if is(Op::ItemSetModulate) || is(Op::ItemSetSelfModulate) {
            5
        } else if is(Op::ItemSetCustomRect) || is(Op::ItemSetCopyToBackbuffer) {
            6
        } else if is(Op::ItemSetTransform) || is(Op::ItemSetCanvasGroupMode) {
            7
        } else {
            panic!("operation {op} at word {i} has no length here");
        };
        i += 1 + len;
    }
    out
}

/// One receiver with a stream state, applying what changed as the validator would report it.
pub(in crate::plan) struct Receiver {
    pub(in crate::plan) p: Planner,
    pub(in crate::plan) st: ResolvedState,
    last: ResolvedState,
    library: HashMap<String, Library>,
    pub(in crate::plan) provided: HashMap<Hash, Vec<u8>>,
    notes: Vec<(Id, String)>,
    adds: usize,
    removes: usize,
}

impl Receiver {
    pub(in crate::plan) fn new() -> Receiver {
        Receiver::with_grant(true)
    }

    pub(in crate::plan) fn with_grant(granted: bool) -> Receiver {
        let mut p = Planner::new();
        p.set_canvas2d(granted);
        let mut st = ResolvedState::empty(render_stream_core::wire::LATEST);
        st.canvases.insert(
            1,
            Canvas {
                id: 1,
                origin: Origin::Created,
                root: true,
                attached: true,
                layer: 0,
                sublayer: 0,
                xform: IDENTITY,
                modulate: WHITE,
                items: vec![],
            },
        );
        let mut r = Receiver {
            p,
            last: st.clone(),
            st,
            library: HashMap::new(),
            provided: HashMap::new(),
            notes: vec![],
            adds: 0,
            removes: 0,
        };
        r.begin();
        r
    }

    fn begin(&mut self) {
        let mut ops = OpBuf::default();
        self.p.begin_session(&mut ops, [0.0; 4], IDENTITY, -1);
    }

    /// A shader, a material of it and an item that names the material, all with this id.
    pub(in crate::plan) fn draw(&mut self, id: Id, code: &str) {
        self.shader(id, code);
        self.st.materials.insert(
            id,
            Material {
                id,
                origin: Origin::Created,
                status: EntryStatus::Ok,
                reason: None,
                version: 1,
                shader: Some(id),
                params: vec![],
            },
        );
        self.st.items.insert(
            id,
            Item {
                id,
                origin: Origin::Created,
                parent: Some(ON_ROOT),
                children: Vec::new(),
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
                material: Some(id),
                use_parent_material: false,
                instance_params: Vec::new(),
                canvas_group: None,
                copy_to_backbuffer: None,
                use_identity_transform: false,
                skeleton: None,
                light_mask: 1,
                content_version: 1,
                xform: IDENTITY,
                modulate: WHITE,
                self_modulate: WHITE,
                custom_rect_rect: [0.0; 4],
                commands: Commands::default(),
            },
        );
        self.st.canvases.get_mut(&1).unwrap().items.push(id);
    }

    fn shader(&mut self, id: Id, code: &str) {
        let version = self.st.shaders.get(&id).map_or(1, |s| s.version + 1);
        let hash = Hash([(self.library.len() + 1) as u8; 32]);
        self.library
            .insert(hash.to_hex(), Library::Ok(code.to_string()));
        self.st.shaders.insert(
            id,
            Shader {
                id,
                origin: Origin::Created,
                status: EntryStatus::Ok,
                reason: None,
                version,
                mode: Some(ShaderMode::CanvasItem),
                source: Some(ShaderSource::Withheld),
                hash: Some(hash),
                payload_bytes: code.len() as i64,
                builtin: None,
                process: None,
                uses: if code.contains("global") {
                    vec![ShaderUse::GlobalUniform]
                } else {
                    vec![]
                },
                default_textures: vec![],
            },
        );
    }

    fn erase(&mut self, id: Id) {
        self.st.items.remove(&id);
        self.st.materials.remove(&id);
        self.st.shaders.remove(&id);
        self.st
            .canvases
            .get_mut(&1)
            .unwrap()
            .items
            .retain(|&x| x != id);
    }

    fn global(&mut self, name: &str, ty: VariantType, value: ParamValue) {
        self.unlist(name);
        let at = self.st.globals.partition_point(|p| &*p.name < name);
        self.st.globals.insert(
            at,
            Param {
                name: name.into(),
                ty,
                value,
            },
        );
    }

    fn float(&mut self, name: &str, value: f64) {
        self.global(name, VariantType::Float, ParamValue::Scalar(value));
    }

    fn unlist(&mut self, name: &str) {
        self.st.globals.retain(|p| &*p.name != name);
    }

    /// An image of `side` pixels square.
    pub(in crate::plan) fn image(&mut self, id: Id, side: u32) {
        let data = vec![255; (side * side * 4) as usize];
        let meta = format!(
            r#"{{"type":"texture-2d","format":"RGBA8","width":{side},"height":{side},"mipmaps":false,"data_bytes":{}}}"#,
            data.len()
        );
        let mut body = payload::GRT1_MAGIC.to_vec();
        body.extend((meta.len() as u32).to_le_bytes());
        body.extend(meta.as_bytes());
        body.extend((data.len() as u32).to_le_bytes());
        body.extend(&data);
        let hash = Hash([100 + side as u8; 32]);
        let version = self.st.textures.get(&id).map_or(1, |t| t.version + 1);
        self.st.textures.insert(
            id,
            Texture {
                id,
                origin: Origin::Created,
                adopted_content: None,
                kind: TextureKind::Image,
                status: EntryStatus::Ok,
                reason: None,
                version,
                hash: Some(hash),
                format: Some("RGBA8".into()),
                source_format: None,
                width: side.into(),
                height: side.into(),
                mipmaps: false,
                payload_bytes: data.len() as i64,
                variants: vec![],
                pending: Default::default(),
                size_override: None,
                viewport: None,
                target: None,
                canvas: None,
            },
        );
        self.provided.insert(hash, body);
    }

    /// Reports what changed since the last report to the planner.
    fn accept(&mut self) {
        fn changed<T: PartialEq>(now: &IdTable<T>, last: &IdTable<T>, out: &mut BTreeSet<Id>) {
            out.extend(
                now.iter()
                    .filter(|(id, e)| last.get(id) != Some(e))
                    .map(|(id, _)| *id),
            );
            out.extend(
                last.iter()
                    .filter(|(id, _)| now.get(id).is_none())
                    .map(|(id, _)| *id),
            );
        }
        let t = &mut self.p.touched;
        changed(&self.st.canvases, &self.last.canvases, &mut t.canvases);
        changed(&self.st.items, &self.last.items, &mut t.items);
        changed(&self.st.shaders, &self.last.shaders, &mut t.shaders);
        changed(&self.st.materials, &self.last.materials, &mut t.materials);
        changed(&self.st.textures, &self.last.textures, &mut t.textures);
        self.last = self.st.clone();
    }

    fn apply(&mut self) -> Vec<Call> {
        let (ops, stats) = self.apply_ops();
        self.notes = skipped_notes(&stats);
        self.count(decode(&ops))
    }

    /// One apply's operations and statistics.
    pub(in crate::plan) fn apply_ops(&mut self) -> (OpBuf, Vt) {
        self.accept();
        let payloads = Payloads {
            provided: &self.provided,
            library: &self.library,
            dynamic: &DynamicMeshes::default(),
            multimeshes: &MmStore::default(),
            particle_emits: &[],
        };
        let mut ops = OpBuf::default();
        let mut stats = Vt::new();
        self.p
            .apply(&self.st, &payloads, &mut ops, &mut stats)
            .unwrap();
        (ops, stats)
    }

    pub(in crate::plan) fn end(&mut self) -> Vec<Call> {
        let mut ops = OpBuf::default();
        self.p.dispose(&mut ops);
        self.last = ResolvedState::empty(render_stream_core::wire::LATEST);
        self.count(decode(&ops))
    }

    fn count(&mut self, calls: Vec<Call>) -> Vec<Call> {
        for c in &calls {
            self.adds += usize::from(matches!(c, Call::Add(..)));
            self.removes += usize::from(matches!(c, Call::Remove(..)));
        }
        calls
    }

    /// The private name of a stream global.
    fn private(&self, name: &str) -> String {
        format!("{}{name}", self.p.globals.instance.as_deref().unwrap())
    }

    fn shader_handle(&self, id: Id) -> u32 {
        shader_rid(self.p.shaders[&id].handle)
    }

    fn material_rid(&self, id: Id) -> u32 {
        RidRef::Material(self.p.materials[&id].handle).word()
    }

    fn texture_rid(&self, id: Id) -> Vec<u8> {
        rid_value(RidRef::Texture(self.p.textures[&id].handle))
    }
}

/// The (shader, reason) rows of an apply's `skipped_shaders` statistic.
fn skipped_notes(stats: &Vt) -> Vec<(Id, String)> {
    let out = &stats.out;
    let key = b"skipped_shaders";
    let mut at = out.windows(key.len()).position(|w| w == key).unwrap() + key.len();
    let u32_at = |at: &mut usize| {
        let v = u32::from_le_bytes(out[*at..*at + 4].try_into().unwrap());
        *at += 4;
        v as usize
    };
    assert_eq!(out[at], crate::vt::T_ARRAY);
    at += 1;
    let rows = u32_at(&mut at);
    let mut notes = Vec::new();
    for _ in 0..rows {
        assert_eq!(out[at], crate::vt::T_DICT);
        at += 1;
        let (mut id, mut reason) = (0, String::new());
        for _ in 0..u32_at(&mut at) {
            let n = u32_at(&mut at);
            let name = std::str::from_utf8(&out[at..at + n]).unwrap().to_string();
            at += n;
            let ty = out[at];
            at += 1;
            if ty == crate::vt::T_INT {
                let v = i64::from_le_bytes(out[at..at + 8].try_into().unwrap());
                at += 8;
                if name == "id" {
                    id = v as Id;
                }
            } else {
                assert_eq!(ty, crate::vt::T_STRING);
                let n = u32_at(&mut at);
                if name == "reason" {
                    reason = String::from_utf8(out[at..at + n].to_vec()).unwrap();
                }
                at += n;
            }
        }
        notes.push((id, reason));
    }
    notes
}

fn variant(write: impl FnOnce(&mut Vt)) -> Vec<u8> {
    let mut v = Vt::new();
    write(&mut v);
    v.out
}

fn float_value(x: f64) -> Vec<u8> {
    variant(|v| v.float(x))
}

fn rid_value(r: RidRef) -> Vec<u8> {
    variant(|v| v.rid(r))
}

fn body(declaration: &str, read: &str) -> String {
    format!(
        "shader_type canvas_item;\nglobal uniform {declaration};\n\
         void fragment() {{ COLOR.r = float({read}); }}\n"
    )
}

fn float_body(name: &str) -> String {
    body(&format!("float {name}"), name)
}

fn background_receiver(code: &str) -> Receiver {
    let mut r = Receiver::new();
    r.p.enable_test_background();
    r.draw(10, code);
    r.st.items
        .get_mut(&10)
        .unwrap()
        .commands
        .list
        .push(Command::Rect {
            aa: false,
            rect: [0., 0., 64., 32.],
            color: WHITE,
        });
    r
}

fn background_draw(r: &mut Receiver, refresh: bool) {
    r.apply_ops();
    let mut ops = OpBuf::default();
    r.p.plan_background(&r.st, &mut ops);
    let ticket =
        r.p.pending_ticket()
            .unwrap_or_else(|| panic!("missing draw, refresh={refresh}"));
    if refresh {
        assert!(!ops.words.contains(&(ops::BackgroundOp::Release as u32)));
        let stats: serde_json::Value =
            serde_json::from_str(&r.p.background.as_ref().unwrap().stats()).unwrap();
        assert_eq!(stats["roots"][0]["last_invalidation"]["reason"], "Payload");
    }
    assert!(r.p.report_background(ticket, true, &mut ops));
    assert_eq!(ops.words, [ops::BackgroundOp::Show as u32]);
}

fn background_reused(r: &mut Receiver) {
    r.apply_ops();
    let mut ops = OpBuf::default();
    r.p.plan_background(&r.st, &mut ops);
    assert!(ops.words.is_empty());
    assert_eq!(r.p.private_root(), Some(10));
}

#[test]
fn static_background_refreshes_on_global_value_and_removal() {
    let mut r = background_receiver(&float_body("g"));
    r.float("g", 1.0);
    background_draw(&mut r, false);
    r.float("g", 0.75);
    background_draw(&mut r, true);
    background_reused(&mut r);
    r.unlist("g");
    background_draw(&mut r, true);
    assert!(r.p.globals.is_blocked(10));
}

#[test]
fn static_background_refreshes_when_missing_global_arrives() {
    let mut r = background_receiver(&float_body("g"));
    background_draw(&mut r, false);
    assert!(r.p.globals.is_blocked(10));
    r.float("g", 1.0);
    background_draw(&mut r, true);
    assert!(!r.p.globals.is_blocked(10));
    background_reused(&mut r);
}

#[test]
fn static_background_refreshes_on_sampler_rebinding() {
    let mut r = background_receiver(&body("sampler2D t", "texture(t, UV).r"));
    r.image(5, 4);
    r.image(6, 8);
    r.global("t", VariantType::Rid, ParamValue::Tex(5));
    background_draw(&mut r, false);
    r.global("t", VariantType::Rid, ParamValue::Tex(6));
    background_draw(&mut r, true);
    background_reused(&mut r);
}

#[test]
fn static_background_only_watches_the_inherited_shader_globals() {
    let mut r = background_receiver(&float_body("own"));
    r.draw(5, &float_body("parent"));
    r.draw(20, &float_body("outside"));
    r.st.canvases.get_mut(&1).unwrap().items = vec![5, 20];
    r.st.items.get_mut(&5).unwrap().children.push(10);
    let item = r.st.items.get_mut(&10).unwrap();
    item.parent = Some(Parent {
        kind: ParentKind::Item,
        id: 5,
    });
    item.use_parent_material = true;
    r.float("own", 1.0);
    r.float("parent", 1.0);
    r.float("outside", 1.0);
    background_draw(&mut r, false);
    r.float("outside", 0.5);
    r.float("own", 0.5);
    background_reused(&mut r);
    r.float("parent", 0.5);
    background_draw(&mut r, true);
}

#[test]
fn every_declared_type_reaches_godot_with_the_value_its_setter_takes() {
    use ParamValue::{Flat, Nil, Scalar};
    use VariantType as T;
    let floats = |n: u32| (0..n).map(|k| f64::from(k) + 0.5).collect::<Vec<_>>();
    let ints = |n: u32| (0..n).map(|k| f64::from(k) - 2.0).collect::<Vec<_>>();
    let math_f = |ty: u8, n: u32| variant(|v| v.math_f(ty, &floats(n)));
    let math_i = |ty: u8, n: u32| {
        variant(|v| v.math_i(ty, &ints(n).iter().map(|&x| x as i64).collect::<Vec<_>>()))
    };
    let int = |x: i64| variant(|v| v.int(x));
    // (declared, the stream's type and value, Godot's type, the setter's value)
    let rows: Vec<(&str, T, ParamValue, u32, Vec<u8>)> = vec![
        ("bool", T::Bool, Scalar(1.0), 0, variant(|v| v.bool(true))),
        // Bits above the vector's size are not the vector's.
        ("bvec2", T::Int, Scalar(6.0), 1, int(2)),
        ("bvec3", T::Int, Scalar(13.0), 2, int(5)),
        ("bvec4", T::Int, Scalar(29.0), 3, int(13)),
        // An `int` holds the low 32 bits with a sign, a `uint` without one.
        ("int", T::Int, Scalar(4_294_967_295.0), 4, int(-1)),
        ("uint", T::Int, Scalar(-1.0), 9, int(4_294_967_295)),
        (
            "ivec2",
            T::Vector2i,
            Flat(ints(2)),
            5,
            math_i(gd::VECTOR2I, 2),
        ),
        (
            "ivec3",
            T::Vector3i,
            Flat(ints(3)),
            6,
            math_i(gd::VECTOR3I, 3),
        ),
        (
            "ivec4",
            T::Vector4i,
            Flat(ints(4)),
            7,
            math_i(gd::VECTOR4I, 4),
        ),
        ("ivec4", T::Rect2i, Flat(ints(4)), 8, math_i(gd::RECT2I, 4)),
        (
            "uvec2",
            T::Vector2i,
            Flat(ints(2)),
            10,
            math_i(gd::VECTOR2I, 2),
        ),
        (
            "uvec3",
            T::Vector3i,
            Flat(ints(3)),
            11,
            math_i(gd::VECTOR3I, 3),
        ),
        (
            "uvec4",
            T::Vector4i,
            Flat(ints(4)),
            12,
            math_i(gd::VECTOR4I, 4),
        ),
        ("float", T::Float, Scalar(3.0), 13, float_value(3.0)),
        (
            "vec2",
            T::Vector2,
            Flat(floats(2)),
            14,
            math_f(gd::VECTOR2, 2),
        ),
        (
            "vec3",
            T::Vector3,
            Flat(floats(3)),
            15,
            math_f(gd::VECTOR3, 3),
        ),
        (
            "vec4",
            T::Vector4,
            Flat(floats(4)),
            16,
            math_f(gd::VECTOR4, 4),
        ),
        ("vec4", T::Color, Flat(floats(4)), 17, math_f(gd::COLOR, 4)),
        ("vec4", T::Rect2, Flat(floats(4)), 18, math_f(gd::RECT2, 4)),
        (
            "mat2",
            T::PackedFloat32Array,
            Flat(floats(4)),
            19,
            variant(|v| v.packed_f(gd::PACKED_FLOAT32_ARRAY, 4, &floats(4))),
        ),
        ("mat3", T::Basis, Flat(floats(9)), 20, math_f(gd::BASIS, 9)),
        (
            "mat3",
            T::Transform2d,
            Flat(floats(6)),
            22,
            math_f(gd::TRANSFORM2D, 6),
        ),
        (
            "mat4",
            T::Projection,
            Flat(floats(16)),
            21,
            math_f(gd::PROJECTION, 16),
        ),
        (
            "mat4",
            T::Transform3d,
            Flat(floats(12)),
            23,
            math_f(gd::TRANSFORM3D, 12),
        ),
        ("sampler2D", T::Nil, Nil, 24, variant(Vt::nil)),
    ];
    for (declared, ty, value, godot, sent) in rows {
        let mut r = Receiver::new();
        r.global("g", ty, value);
        r.draw(1, &body(&format!("{declared} g"), "1.0"));
        let calls = r.apply();
        let name = r.private("g");
        assert!(
            calls.contains(&Call::Add(name.clone(), godot, sent)),
            "{declared} from {}: {calls:?} {:?}",
            ty.as_str(),
            r.notes
        );
        let code = body(&format!("{declared} {name}"), "1.0");
        assert!(calls.contains(&Call::Code(r.shader_handle(1), code)));
    }
}

#[test]
fn a_declaration_the_value_does_not_fit_is_noted_and_nothing_is_added() {
    let mut r = Receiver::new();
    r.global("g", VariantType::Vector2, ParamValue::Flat(vec![1.0, 2.0]));
    r.draw(1, &float_body("g"));
    r.draw(2, "shader_type canvas_item;\nfloat global_free;\n");
    // Marked as using globals by the stream, with none in the text.
    r.st.shaders.get_mut(&2).unwrap().uses = vec![ShaderUse::GlobalUniform];
    r.draw(
        3,
        &body("float g", "g").replace("void", "struct S { float g; };\nvoid"),
    );
    let calls = r.apply();
    assert_eq!(
        r.notes,
        [
            (1, "shader-global-type".to_string()),
            (2, "shader-global-rewrite".to_string()),
            (3, "shader-global-rewrite".to_string()),
        ]
    );
    assert!(!calls
        .iter()
        .any(|c| matches!(c, Call::Add(..) | Call::Code(..))));
}

#[test]
fn without_the_grant_the_bodies_and_operations_are_as_before() {
    let mut r = Receiver::with_grant(false);
    r.float("g", 2.0);
    r.draw(1, &float_body("g"));
    let calls = r.apply();
    let (shader, material) = (r.shader_handle(1), r.material_rid(1));
    assert_eq!(
        calls,
        [
            Call::ShaderCreate(shader),
            Call::Code(shader, float_body("g")),
            Call::Bind(material, shader),
        ]
    );
    r.float("g", 3.0);
    assert_eq!(r.apply(), []);
    assert!(r.end().iter().all(|c| matches!(c, Call::Free(_))));
    assert_eq!((r.adds, r.removes), (0, 0));
}

#[test]
fn a_global_follows_the_stream_from_missing_to_removed_and_back() {
    let mut r = Receiver::new();
    r.draw(1, &float_body("g"));
    // The shader comes first: it has no code and its material no shader.
    let calls = r.apply();
    let (shader, material) = (r.shader_handle(1), r.material_rid(1));
    assert_eq!(calls, [Call::ShaderCreate(shader)]);
    assert_eq!(r.notes, [(1, "shader-global-missing".to_string())]);

    // The global arrives: the same shader is compiled, after the global exists.
    let name = r.private("g");
    let code = Call::Code(shader, body(&format!("float {name}"), &name));
    r.float("g", 2.0);
    assert_eq!(
        r.apply(),
        [
            Call::Add(name.clone(), 13, float_value(2.0)),
            code.clone(),
            Call::Bind(material, shader),
        ]
    );
    assert_eq!(r.notes, []);
    assert_eq!(r.apply(), []);

    // A change is a set and nothing else.
    r.float("g", 5.0);
    assert_eq!(r.apply(), [Call::Set(name.clone(), float_value(5.0))]);

    // The rendered replay's sabotage keeps a changed global's earlier value.
    r.p.sab.skip_global_set = true;
    r.float("g", 6.0);
    assert_eq!(r.apply(), []);
    r.p.sab.skip_global_set = false;
    r.float("g", 5.0);
    assert_eq!(r.apply(), [Call::Set(name.clone(), float_value(5.0))]);

    // Removed: the code that names it goes first, then the global.
    r.unlist("g");
    let calls = r.apply();
    let fresh = r.shader_handle(1);
    assert_ne!(fresh, shader);
    assert_eq!(
        calls,
        [
            Call::Free(shader),
            Call::ShaderCreate(fresh),
            Call::Remove(name.clone()),
            Call::Bind(material, NO_RID),
        ]
    );
    assert_eq!(r.notes, [(1, "shader-global-missing".to_string())]);

    r.float("g", 7.0);
    assert_eq!(
        r.apply(),
        [
            Call::Add(name.clone(), 13, float_value(7.0)),
            Call::Code(fresh, body(&format!("float {name}"), &name)),
            Call::Bind(material, fresh),
        ]
    );
    assert_eq!((r.adds, r.removes), (2, 1));
}

#[test]
fn a_global_that_comes_first_is_added_when_a_shader_needs_it() {
    let mut r = Receiver::new();
    r.float("g", 2.0);
    r.float("unread", 1.0);
    assert_eq!(r.apply(), []);
    r.draw(1, &float_body("g"));
    let calls = r.apply();
    let name = r.private("g");
    // The global exists before the code that names it.
    assert_eq!(calls[0], Call::Add(name, 13, float_value(2.0)));
    assert_eq!(calls[1], Call::ShaderCreate(r.shader_handle(1)));
    assert_eq!((r.adds, r.removes), (1, 0));
}

#[test]
fn a_shader_needs_every_one_of_its_globals() {
    let mut r = Receiver::new();
    r.float("a", 1.0);
    r.draw(
        1,
        "shader_type canvas_item;\nglobal uniform float a;\nglobal uniform float b;\n",
    );
    r.apply();
    assert_eq!((r.adds, r.removes), (0, 0));
    r.float("b", 1.0);
    r.apply();
    assert_eq!(r.adds, 2);
}

#[test]
fn a_new_body_releases_the_global_the_old_one_read() {
    let mut r = Receiver::new();
    r.float("g", 1.0);
    r.draw(1, &float_body("g"));
    r.apply();
    let (shader, material, name) = (r.shader_handle(1), r.material_rid(1), r.private("g"));

    // A body that is refused does not leave the old code compiled.
    r.shader(1, &float_body("absent"));
    r.unlist("g");
    let calls = r.apply();
    let fresh = r.shader_handle(1);
    assert_eq!(
        calls,
        [
            Call::Free(shader),
            Call::ShaderCreate(fresh),
            Call::Remove(name),
            Call::Bind(material, NO_RID),
        ]
    );

    // A body without globals is compiled as any other.
    let plain = "shader_type canvas_item;\n";
    r.shader(1, plain);
    assert_eq!(
        r.apply(),
        [Call::Code(fresh, plain.into()), Call::Bind(material, fresh)]
    );
}

#[test]
fn the_first_declared_type_holds_while_a_shader_with_it_lives() {
    let mut r = Receiver::new();
    r.global("g", VariantType::Int, ParamValue::Scalar(3.0));
    let as_int = body("int g", "g");
    let as_uint = body("uint g", "g");
    // The higher id comes first, so the order of arrival decides and not the id.
    r.draw(2, &as_int);
    r.apply();
    r.draw(1, &as_uint);
    let calls = r.apply();
    assert_eq!(r.notes, [(1, "shader-global-type".to_string())]);
    assert_eq!(calls, [Call::ShaderCreate(r.shader_handle(1))]);

    // Its last shader goes: the name takes the next type.
    let (name, waiting, material) = (r.private("g"), r.shader_handle(1), r.material_rid(1));
    r.erase(2);
    let calls = r.apply();
    assert_eq!(r.notes, []);
    let int = |x| variant(|v| v.int(x));
    let code = body(&format!("uint {name}"), "g").replace("float(g)", &format!("float({name})"));
    let remove = calls.iter().position(|c| *c == Call::Remove(name.clone()));
    let add = calls
        .iter()
        .position(|c| *c == Call::Add(name.clone(), 9, int(3)));
    assert!(remove.unwrap() < add.unwrap(), "{calls:?}");
    assert!(calls.contains(&Call::Code(waiting, code)), "{calls:?}");
    assert!(calls.contains(&Call::Bind(material, waiting)), "{calls:?}");
    r.end();
    assert_eq!((r.adds, r.removes), (2, 2));
}

#[test]
fn an_unchanged_shader_keeps_its_type_against_another_shaders_new_body() {
    let mut r = Receiver::new();
    r.global("g", VariantType::Int, ParamValue::Scalar(3.0));
    r.draw(1, &body("int g", "g"));
    r.draw(2, &body("int g", "g"));
    r.apply();
    let (old, material) = (r.shader_handle(1), r.material_rid(1));
    // The lower id's new body wants another type for the name both held.
    r.shader(1, &body("uint g", "g"));
    let calls = r.apply();
    assert_eq!(r.notes, [(1, "shader-global-type".to_string())]);
    let fresh = r.shader_handle(1);
    assert_eq!(
        calls,
        [
            Call::Free(old),
            Call::ShaderCreate(fresh),
            Call::Bind(material, NO_RID),
        ]
    );
}

#[test]
fn a_declared_initializer_leaves_the_stream_value() {
    let mut r = Receiver::new();
    r.float("g", 0.25);
    r.draw(1, &body("float g = 0.5", "g"));
    let calls = r.apply();
    assert_eq!(r.notes, []);
    assert!(calls.contains(&Call::Add(r.private("g"), 13, float_value(0.25))));
}

#[test]
fn a_new_value_type_replaces_the_godot_global_and_keeps_the_code() {
    let mut r = Receiver::new();
    let four = ParamValue::Flat(vec![0.0, 0.25, 0.5, 1.0]);
    r.global("g", VariantType::Color, four.clone());
    r.draw(1, &body("vec4 g", "g.x"));
    r.apply();
    let name = r.private("g");
    r.global("g", VariantType::Vector4, four);
    let value = variant(|v| v.math_f(gd::VECTOR4, &[0.0, 0.25, 0.5, 1.0]));
    assert_eq!(
        r.apply(),
        [Call::Remove(name.clone()), Call::Add(name, 16, value)]
    );
}

#[test]
fn two_receivers_write_their_own_names() {
    let mut a = Receiver::new();
    let mut b = Receiver::new();
    for (r, value) in [(&mut a, 1.0), (&mut b, 2.0)] {
        r.float("g", value);
        r.draw(1, &float_body("g"));
    }
    let (first, second) = (a.apply(), b.apply());
    let (x, y) = (a.private("g"), b.private("g"));
    assert_ne!(x, y);
    assert!(first.contains(&Call::Add(x.clone(), 13, float_value(1.0))));
    assert!(second.contains(&Call::Add(y.clone(), 13, float_value(2.0))));
    a.float("g", 3.0);
    assert_eq!(a.apply(), [Call::Set(x, float_value(3.0))]);
    assert_eq!(b.apply(), []);
}

#[test]
fn a_sampler_global_follows_its_texture_and_lets_go_first() {
    let mut r = Receiver::new();
    r.image(5, 2);
    r.global("t", VariantType::Rid, ParamValue::Tex(5));
    r.draw(1, "shader_type canvas_item;\nglobal uniform sampler2D t;\n");
    r.accept();
    let needed = r.p.needed(&r.st);
    assert_eq!(needed.hashes, [r.st.textures[&5].hash.unwrap()]);
    let calls = r.apply();
    let name = r.private("t");
    assert!(
        calls.contains(&Call::Add(name.clone(), 24, r.texture_rid(5))),
        "{calls:?}"
    );
    assert_eq!(r.apply(), []);

    // Another size is another texture under the same RID: it is bound again.
    r.image(5, 4);
    let rid = RidRef::Texture(r.p.textures[&5].handle);
    assert_eq!(
        r.apply(),
        [
            Call::Set(name.clone(), rid_value(RidRef::None)),
            Call::TextureReplace(rid.word()),
            Call::Set(name.clone(), rid_value(rid)),
        ]
    );

    // Freed: the global lets go before the RID does.
    r.st.textures.remove(&5);
    r.global("t", VariantType::Nil, ParamValue::Nil);
    let calls = r.apply();
    assert_eq!(
        calls[..2],
        [
            Call::Set(name.clone(), rid_value(RidRef::None)),
            Call::Free(rid.word()),
        ],
        "{calls:?}"
    );
}

#[test]
fn a_session_end_removes_the_globals_after_materials_and_shaders() {
    let mut r = Receiver::new();
    r.image(5, 2);
    r.global("t", VariantType::Rid, ParamValue::Tex(5));
    r.float("g", 1.0);
    r.draw(1, "shader_type canvas_item;\nglobal uniform sampler2D t;\n");
    r.draw(2, &float_body("g"));
    r.apply();
    let prefixed = [r.private("g"), r.private("t")];
    let texture = RidRef::Texture(r.p.textures[&5].handle).word();
    let dead = [
        r.material_rid(1),
        r.material_rid(2),
        r.shader_handle(1),
        r.shader_handle(2),
    ];
    let calls = r.end();
    let at = |c: Call| {
        calls
            .iter()
            .position(|x| *x == c)
            .unwrap_or_else(|| panic!("{c:?}"))
    };
    assert!(at(Call::Set(prefixed[1].clone(), rid_value(RidRef::None))) < at(Call::Free(texture)));
    let last_free = dead
        .map(|rid| at(Call::Free(rid)))
        .into_iter()
        .max()
        .unwrap();
    for name in &prefixed {
        assert!(at(Call::Remove(name.clone())) > last_free, "{calls:?}");
    }
    assert_eq!((r.adds, r.removes), (2, 2));

    // The same receiver's next session adds them again, under the same names.
    r.begin();
    let calls = r.apply();
    assert!(calls.contains(&Call::Add(prefixed[0].clone(), 13, float_value(1.0))));
    assert_eq!(r.adds, 4);
    r.end();
    assert_eq!(r.removes, 4);
}
