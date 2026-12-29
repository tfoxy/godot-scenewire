// Applier unit tests over hand-built resolved states (no decoder, no GPU).

use fixture_core::apply::payloads::{self, PayloadStore};
use fixture_core::apply::*;
use fixture_core::state::*;
use gsw_canvas_draw_list::Format;

fn item(id: Id, parent: Parent, commands: Commands) -> Item {
    Item {
        id,
        origin: Origin::Created,
        parent: Some(parent),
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
        commands,
    }
}

fn rect_cmds(r: [f32; 4], c: [f32; 4]) -> Commands {
    Commands {
        list: vec![Command::Rect {
            aa: false,
            rect: r,
            color: c,
        }],
        ..Commands::default()
    }
}

fn root() -> Canvas {
    Canvas {
        id: 1,
        origin: Origin::RootQuery,
        root: true,
        attached: true,
        layer: 0,
        sublayer: 0,
        items: Vec::new(),
        xform: geom::IDENTITY,
        modulate: [1.0; 4],
    }
}

fn viewport() -> Viewport {
    Viewport {
        width: 64,
        height: 32,
        clear: [0.2, 0.2, 0.4, 1.0],
        global_xform: geom::IDENTITY,
        cull_mask: 0xffff_ffff,
        format: Format::Rgb10A2,
    }
}

fn state_with(items: Vec<Item>) -> ResolvedState {
    let mut s = ResolvedState::empty(6);
    let mut c = root();
    for it in items {
        if it.parent.map(|p| p.kind) == Some(ParentKind::Canvas) {
            c.items.push(it.id);
        }
        s.items.insert(it.id, it);
    }
    s.canvases.insert(1, c);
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

const ON_ROOT: Parent = Parent {
    kind: ParentKind::Canvas,
    id: 1,
};

fn synthetic() -> (ResolvedState, Applier, PayloadStore) {
    use fixture_core::apply::programs::{ProgramEntry, ProgramInfo};
    let mut items: Vec<_> = (1..=10)
        .map(|id| item(id, ON_ROOT, rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0; 4])))
        .collect();
    items[2].material = Some(1);
    items[3].self_modulate[3] = 0.0;
    items[4].commands.list = vec![Command::Multimesh {
        multimesh: 1,
        tex: None,
    }];
    items[5].commands.list = vec![Command::MsdfTextureRectRegion {
        tex: Some(5),
        outline: 0,
        rect: [0.0, 0.0, 8.0, 8.0],
        src: [0.0, 0.0, 1.0, 1.0],
        modulate: [1.0; 4],
        px_range: 4.0,
        scale: 1.0,
    }];
    items[6].canvas_group = Some(CanvasGroup {
        mode: CanvasGroupMode::ClipOnly,
        clear_margin: 0.0,
        fit_empty: false,
        fit_margin: 0.0,
        blur_mipmaps: false,
    });
    items[7].material = Some(2);
    items[7].instance_params.push(Param {
        name: "diagnostic_unused".into(),
        ty: VariantType::Float,
        value: ParamValue::Scalar(1.0),
    });
    items[8].commands.list = vec![Command::TextureRect {
        tex: Some(5),
        tile: false,
        transpose: false,
        rect: [0.0, 0.0, 64.0, 32.0],
        modulate: [1.0; 4],
    }];
    items[9].parent = Some(Parent {
        kind: ParentKind::Item,
        id: 3,
    });
    items[9].use_parent_material = true;
    items[2].children.push(10);
    let mut s = state_with(items);
    s.version = 10;
    let code = include_str!("fixtures/transition.gdshader");
    let mut a = Applier::new(viewport());
    a.set_cover_min_area(0);
    let mut store = PayloadStore::default();
    for id in [1, 2] {
        let hash = Hash([id as u8; 32]);
        s.shaders.insert(
            id,
            Shader {
                id,
                origin: Origin::Created,
                status: EntryStatus::Ok,
                reason: None,
                version: 1,
                mode: Some(ShaderMode::CanvasItem),
                source: Some(ShaderSource::Payload),
                hash: Some(hash),
                payload_bytes: code.len() as i64,
                builtin: None,
                process: None,
                uses: if id == 2 {
                    vec![ShaderUse::ScreenTexture]
                } else {
                    vec![]
                },
                default_textures: vec![],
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
                shader: Some(id),
                params: vec![],
            },
        );
        let code = if id == 1 {
            code
        } else {
            "shader_type canvas_item; uniform sampler2D screen : hint_screen_texture; void fragment(){COLOR=vec4(1.0);}"
        };
        store.shaders.insert(hash, code.into());
        let mut info=ProgramInfo::from_meta_json(id,
            r#"{"blend":"mix","lightMode":"normal","uniforms":[{"name":"threshold","type":"float","components":1,"integer":false,"unset":[0]}],"samplers":[{"name":"transitionTex","filter":"linear","repeat":false}]}"#).unwrap().with_code(code);
        if id == 2 {
            info.screen = Some(false);
        }
        a.set_program(hash, ProgramEntry::Ready(info));
    }
    let hash = Hash([9; 32]);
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
            width: 1,
            height: 1,
            mipmaps: false,
            payload_bytes: 4,
            variants: vec![],
            pending: Default::default(),
            size_override: None,
            canvas: None,
            target: None,
            viewport: None,
        },
    );
    store.textures.insert(
        hash,
        payloads::TexturePixels {
            width: 1,
            height: 1,
            rgba: vec![255; 4].into(),
            format: "RGBA8".into(),
            mipmaps: false,
            data_len: 4,
            encoded_len: 0,
            refetchable: false,
            released: false,
            level0_bytes: (4) as u64,
            lower: Default::default(),
            compressed: None,
            half: None,
            floats: None,
            opacity: None,
        }
        .with_opacity(),
    );
    (s, a, store)
}

fn grouped_text() -> (ResolvedState, Applier, PayloadStore) {
    let (mut s, mut a, store) = synthetic();
    a.cover_walk = false;
    s.items.get_mut(&6).unwrap().canvas_group = Some(CanvasGroup {
        mode: CanvasGroupMode::Transparent,
        clear_margin: 0.0,
        fit_empty: false,
        fit_margin: 0.0,
        blur_mipmaps: false,
    });
    s.items.get_mut(&6).unwrap().children = vec![11];
    s.items.insert(
        11,
        item(
            11,
            Parent {
                kind: ParentKind::Item,
                id: 6,
            },
            rect_cmds([1.0, 1.0, 2.0, 2.0], [1.0; 4]),
        ),
    );
    (s, a, store)
}

fn clipped_multimesh() -> (ResolvedState, Applier, PayloadStore) {
    let mut owner = item(
        1,
        ON_ROOT,
        Commands {
            list: vec![Command::Multimesh {
                multimesh: 1,
                tex: None,
            }],
            ..Commands::default()
        },
    );
    owner.clip = true;
    owner.children = vec![2];
    let child = item(
        2,
        Parent {
            kind: ParentKind::Item,
            id: 1,
        },
        rect_cmds([1.0, 1.0, 2.0, 2.0], [1.0; 4]),
    );
    let mut s = state_with(vec![owner, child]);
    s.version = 11;
    s.multimeshes.insert(
        1,
        Multimesh {
            id: 1,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            mesh: Some(1),
            format: MultimeshFormat::D2,
            colors: false,
            custom: false,
            instances: 1,
            visible: -1,
            custom_aabb: Some([0.0, 0.0, 0.0, 8.0, 8.0, 0.0]),
            buffer_sha256: None,
        },
    );
    let mut store = PayloadStore::default();
    let hash = Hash([42; 32]);
    let aabb = [0.0, 0.0, 0.0, 8.0, 8.0, 0.0];
    s.meshes.insert(
        1,
        Mesh {
            id: 1,
            origin: Origin::Created,
            adopted_content: None,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            custom_aabb: [0.0; 6],
            surfaces: vec![MeshSurface {
                hash: Some(hash),
                body_sha256: None,
                payload_bytes: 0,
                primitive: Primitive::Triangles,
                format: 1,
                vertex_count: 3,
                index_count: 0,
            }],
        },
    );
    store.meshes.insert(
        hash,
        payloads::MeshGeometry {
            primitive: Primitive::Triangles,
            positions: vec![[0.0, 0.0], [8.0, 0.0], [0.0, 8.0]],
            colors: None,
            uvs: None,
            indices: None,
            aabb,
            buffers: Default::default(),
            layout: payloads::MeshLayout {
                primitive: Primitive::Triangles,
                format: 1,
                vertex_count: 3,
                index_count: 0,
                buffer_bytes: [0; 4],
                aabb_bits: aabb.map(f32::to_bits),
                uv_scale_bits: [0; 4],
            },
        },
    );
    let floats = [1.0_f32, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0];
    let bytes: Vec<_> = floats.iter().flat_map(|v| v.to_le_bytes()).collect();
    store.multimeshes.ingest(
        &s,
        &[fixture_core::validate::MmBufferRef {
            multimesh: 1,
            start: 0,
            floats: 8,
        }],
        &bytes,
    );
    let mut a = Applier::new(viewport());
    a.cover_walk = false;
    (s, a, store)
}
