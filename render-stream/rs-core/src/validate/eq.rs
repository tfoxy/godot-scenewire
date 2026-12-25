//! State equality, entry validation and bitwise identity helpers.

use super::*;

pub(super) fn where_(seq: i64) -> String {
    format!("transaction seq {seq}")
}

/// statesEqual's number comparison: both rounded to float32, then compared as JSON text (so
/// -0 == 0 and every non-finite value prints `null`).
#[inline]
fn fround_eq(a: f64, b: f64) -> bool {
    let (x, y) = (a as f32, b as f32);
    x == y || (!x.is_finite() && !y.is_finite())
}
#[inline]
fn ieq(a: i64, b: i64) -> bool {
    a == b || fround_eq(a as f64, b as f64)
}
fn feq(a: &[f32], b: &[f32]) -> bool {
    a.len() == b.len()
        && a.iter()
            .zip(b)
            .all(|(&x, &y)| fround_eq(x as f64, y as f64))
}

pub(super) fn texture_states_equal(a: &Texture, b: &Texture) -> bool {
    texture_core_equal(a, b)
        && a.pending == b.pending
        && variants_equal(&a.variants, &b.variants)
}

fn variant_equal(x: &TextureVariant, y: &TextureVariant) -> bool {
    x.encoding == y.encoding
        && x.hash == y.hash
        && ieq(x.payload_bytes, y.payload_bytes)
        && x.format == y.format
        && x.params == y.params
        && x.opacity == y.opacity
}

fn variants_equal(a: &[TextureVariant], b: &[TextureVariant]) -> bool {
    a.len() == b.len() && a.iter().zip(b).all(|(x, y)| variant_equal(x, y))
}

/// at an equal version `variants` may grow --
/// every earlier variant stays identical and more may appear -- and nothing else changes.
pub(super) fn variants_only_grew(prev: &Texture, cur: &Texture) -> bool {
    prev.status != EntryStatus::Freed
        && cur.status != EntryStatus::Freed
        && texture_core_equal(prev, cur)
        && prev.variants.iter().all(|p| {
            cur.variants
                .iter()
                .any(|c| c.encoding == p.encoding && variant_equal(p, c))
        })
}

/// Everything in a texture entry but its `variants`.
fn texture_core_equal(a: &Texture, b: &Texture) -> bool {
    ieq(a.id as i64, b.id as i64)
        && a.origin == b.origin
        && a.adopted_content == b.adopted_content
        && a.source_format == b.source_format
        && a.kind == b.kind
        && a.status == b.status
        && a.reason == b.reason
        && ieq(a.version, b.version)
        && a.hash == b.hash
        && a.format == b.format
        && ieq(a.width, b.width)
        && ieq(a.height, b.height)
        && a.mipmaps == b.mipmaps
        && ieq(a.payload_bytes, b.payload_bytes)
        && a.size_override == b.size_override
        && a.viewport == b.viewport
        && a.target == b.target
        && match (&a.canvas, &b.canvas) {
            (None, None) => true,
            (Some(x), Some(y)) => {
                x.filter == y.filter
                    && x.repeat == y.repeat
                    && maps_equal(&x.maps, &y.maps)
                    && match (x.diffuse, y.diffuse) {
                        (None, None) => true,
                        (Some(p), Some(q)) => ieq(p as i64, q as i64),
                        _ => false,
                    }
            }
            _ => false,
        }
}

fn maps_equal(a: &Option<CanvasMaps>, b: &Option<CanvasMaps>) -> bool {
    match (a, b) {
        (None, None) => true,
        (Some(x), Some(y)) => {
            opt_id_eq(x.normal, y.normal)
                && opt_id_eq(x.specular, y.specular)
                && feq(&x.specular_shininess, &y.specular_shininess)
        }
        _ => false,
    }
}

pub(super) fn mesh_states_equal(a: &Mesh, b: &Mesh) -> bool {
    ieq(a.id as i64, b.id as i64)
        && a.origin == b.origin
        && a.adopted_content == b.adopted_content
        && a.status == b.status
        && a.reason == b.reason
        && ieq(a.version, b.version)
        && feq(&a.custom_aabb, &b.custom_aabb)
        && a.surfaces.len() == b.surfaces.len()
        && a.surfaces.iter().zip(&b.surfaces).all(|(x, y)| {
            x.hash == y.hash
                && x.body_sha256 == y.body_sha256
                && ieq(x.payload_bytes, y.payload_bytes)
                && x.primitive == y.primitive
                && ieq(x.format, y.format)
                && ieq(x.vertex_count, y.vertex_count)
                && ieq(x.index_count, y.index_count)
        })
}

fn opt_id_eq(a: Option<Id>, b: Option<Id>) -> bool {
    match (a, b) {
        (None, None) => true,
        (Some(x), Some(y)) => ieq(x as i64, y as i64),
        _ => false,
    }
}

pub(super) fn shader_states_equal(a: &Shader, b: &Shader) -> bool {
    ieq(a.id as i64, b.id as i64)
        && a.origin == b.origin
        && a.status == b.status
        && a.reason == b.reason
        && ieq(a.version, b.version)
        && a.mode == b.mode
        && a.source == b.source
        && a.hash == b.hash
        && ieq(a.payload_bytes, b.payload_bytes)
        && a.builtin == b.builtin
        && a.uses == b.uses
        && a.default_textures.len() == b.default_textures.len()
        && a.default_textures
            .iter()
            .zip(&b.default_textures)
            .all(|(x, y)| {
                x.name == y.name && ieq(x.index, y.index) && ieq(x.tex as i64, y.tex as i64)
            })
}

fn param_value_eq(a: &ParamValue, b: &ParamValue) -> bool {
    let fe = |x: &[f64], y: &[f64]| {
        x.len() == y.len() && x.iter().zip(y).all(|(&p, &q)| fround_eq(p, q))
    };
    match (a, b) {
        (ParamValue::Nil, ParamValue::Nil) => true,
        (ParamValue::Tex(x), ParamValue::Tex(y)) => ieq(*x as i64, *y as i64),
        (ParamValue::Scalar(x), ParamValue::Scalar(y)) => fround_eq(*x, *y),
        (ParamValue::Flat(x), ParamValue::Flat(y)) => fe(x, y),
        (
            ParamValue::Nested {
                components: c,
                values: x,
            },
            ParamValue::Nested {
                components: d,
                values: y,
            },
        ) => c == d && fe(x, y),
        // A non-finite scalar and a nil both print `null`.
        (ParamValue::Nil, ParamValue::Scalar(x)) | (ParamValue::Scalar(x), ParamValue::Nil) => {
            !(*x as f32).is_finite()
        }
        _ => false,
    }
}

pub(super) fn material_states_equal(a: &Material, b: &Material) -> bool {
    ieq(a.id as i64, b.id as i64)
        && a.origin == b.origin
        && a.status == b.status
        && a.reason == b.reason
        && ieq(a.version, b.version)
        && opt_id_eq(a.shader, b.shader)
        && a.params.len() == b.params.len()
        && a.params
            .iter()
            .zip(&b.params)
            .all(|(x, y)| x.name == y.name && x.ty == y.ty && param_value_eq(&x.value, &y.value))
}

/// `textureEntryFieldErrors`.
pub(super) fn texture_entry_error(t: &Texture) -> Option<&'static str> {
    use EntryStatus::*;
    use TextureKind::*;
    let blank = t.hash.is_none()
        && t.format.is_none()
        && t.width == 0
        && t.height == 0
        && !t.mipmaps
        && t.payload_bytes == 0;
    // render-stream.md "Textures and variants": present exactly on an ok image whose logical size
    // differs from the payload's.
    if let Some([w, h]) = t.size_override {
        if t.kind != Image || t.status != Ok {
            return Some("\"size_override\" needs an \"ok\" image entry");
        }
        if w as i64 == t.width && h as i64 == t.height {
            return Some("\"size_override\" equals the payload's width and height");
        }
    }
    // render-stream.md "Non-root viewports": `proxy-unresolved` only on an unsupported proxy.
    if t.reason == Some("proxy-unresolved") && !(t.kind == Proxy && t.status == Unsupported) {
        return Some("reason \"proxy-unresolved\" needs an \"unsupported\" proxy entry");
    }
    if t.status == Freed {
        if !blank || t.canvas.is_some() || t.reason.is_some() {
            return Some("a \"freed\" entry must have hash/format/canvas/reason null and width/height/payload_bytes 0, mipmaps false");
        }
        if matches!(t.kind, Viewport | Proxy) && !t.variants.is_empty() {
            return Some("a \"freed\" viewport or proxy entry must have variants []");
        }
        return None;
    }
    match t.kind {
        Viewport | Proxy => {
            // Both kinds hold no bytes: every payload field blank, variants [], canvas null.
            if !blank || t.source_format.is_some() || !t.variants.is_empty() || t.canvas.is_some()
            {
                return Some("kind \"viewport\"/\"proxy\" must have hash/format/source_format/canvas null, width/height/payload_bytes 0, mipmaps false and variants []");
            }
            if t.kind == Viewport && t.status == Unsupported {
                return Some("a \"viewport\" entry is never \"unsupported\"");
            }
            if t.status == Ok && t.reason.is_some() {
                return Some("kind \"viewport\"/\"proxy\" status \"ok\" must have reason null");
            }
            if t.status == Unsupported && t.reason != Some("proxy-unresolved") {
                return Some("an \"unsupported\" proxy entry must have reason \"proxy-unresolved\"");
            }
            None
        }
        Image => {
            if t.canvas.is_some() {
                return Some("kind \"image\" must have canvas null");
            }
            if t.status == Ok {
                if t.hash.is_none()
                    || t.format.is_none()
                    || t.width < 1
                    || t.height < 1
                    || t.payload_bytes < 1
                    || t.reason.is_some()
                {
                    return Some("kind \"image\" status \"ok\" needs a hex hash, a format, width/height >= 1, payload_bytes >= 1 and reason null");
                }
            } else if t.hash.is_some() || t.payload_bytes != 0 || t.reason.is_none() {
                return Some("kind \"image\" status \"unsupported\" needs hash null, payload_bytes 0 and a non-null reason");
            }
            None
        }
        Placeholder => {
            if !blank || t.canvas.is_some() {
                return Some("kind \"placeholder\" must have hash/format/canvas null and width/height/payload_bytes 0, mipmaps false");
            }
            if t.status == Ok && t.reason.is_some() {
                return Some("kind \"placeholder\" status \"ok\" must have reason null");
            }
            if t.status == Unsupported && t.reason.is_none() {
                return Some(
                    "kind \"placeholder\" status \"unsupported\" must have a non-null reason",
                );
            }
            None
        }
        Canvas => {
            if !blank || t.canvas.is_none() {
                return Some("kind \"canvas\" must have hash/format null, width/height/payload_bytes 0, mipmaps false, and a non-null canvas");
            }
            if t.status == Ok && t.reason.is_some() {
                return Some("kind \"canvas\" status \"ok\" must have reason null");
            }
            if t.status == Unsupported && t.reason.is_none() {
                return Some("kind \"canvas\" status \"unsupported\" must have a non-null reason");
            }
            None
        }
    }
}

/// `meshEntryFieldErrors`.
pub(super) fn mesh_entry_error(m: &Mesh) -> Option<&'static str> {
    match m.status {
        EntryStatus::Freed => (m.reason.is_some() || !m.surfaces.is_empty())
            .then_some("a \"freed\" entry must have reason null and surfaces []"),
        EntryStatus::Unsupported => (m.reason.is_none() || !m.surfaces.is_empty())
            .then_some("an \"unsupported\" entry needs a non-null reason and surfaces []"),
        EntryStatus::Ok => m
            .reason
            .is_some()
            .then_some("an \"ok\" entry must have reason null"),
    }
}

// ------------------------------------------------------------------------------------- identity

/// Float arrays equal bit for bit (so -0 differs from 0, and a NaN equals only its own bits).
#[inline]
pub(super) fn bits_eq(a: &[f32], b: &[f32]) -> bool {
    a.len() == b.len() && a.iter().zip(b).all(|(x, y)| x.to_bits() == y.to_bits())
}

#[inline]
fn bit_eq(a: f32, b: f32) -> bool {
    a.to_bits() == b.to_bits()
}

pub(crate) fn blank_item() -> Item {
    Item {
        id: 0,
        origin: Origin::Created,
        parent: None,
        children: Vec::new(),
        visible: false,
        draw_index: 0,
        z_index: 0,
        z_relative: false,
        behind: false,
        clip: false,
        custom_rect: false,
        visibility_layer: 0,
        texture_filter: Filter::Default,
        texture_repeat: Repeat::Default,
        material: None,
        use_parent_material: false,
        instance_params: Vec::new(),
        canvas_group: None,
        copy_to_backbuffer: None,
        use_identity_transform: false,
        content_version: 0,
        xform: [0.0; 6],
        modulate: [0.0; 4],
        self_modulate: [0.0; 4],
        custom_rect_rect: [0.0; 4],
        commands: Commands::default(),
    }
}

pub(super) fn root_views_identical(a: &RootView, b: &RootView) -> bool {
    a.canvas_cull_mask == b.canvas_cull_mask
        && a.snap_2d == b.snap_2d
        && a.clear_color.map(f32::to_bits) == b.clear_color.map(f32::to_bits)
}

pub(super) fn params_identical(a: &[Param], b: &[Param]) -> bool {
    let f = |x: &[f64], y: &[f64]| {
        x.len() == y.len() && x.iter().zip(y).all(|(p, q)| p.to_bits() == q.to_bits())
    };
    a.len() == b.len()
        && a.iter().zip(b).all(|(x, y)| {
            x.name == y.name
                && x.ty == y.ty
                && match (&x.value, &y.value) {
                    (ParamValue::Nil, ParamValue::Nil) => true,
                    (ParamValue::Tex(p), ParamValue::Tex(q)) => p == q,
                    (ParamValue::Scalar(p), ParamValue::Scalar(q)) => p.to_bits() == q.to_bits(),
                    (ParamValue::Flat(p), ParamValue::Flat(q)) => f(p, q),
                    (
                        ParamValue::Nested {
                            components: c,
                            values: p,
                        },
                        ParamValue::Nested {
                            components: e,
                            values: q,
                        },
                    ) => c == e && f(p, q),
                    _ => false,
                }
        })
}

pub(super) fn material_identical(a: &Material, b: &Material) -> bool {
    a.id == b.id
        && a.origin == b.origin
        && a.status == b.status
        && a.reason == b.reason
        && a.version == b.version
        && a.shader == b.shader
        && params_identical(&a.params, &b.params)
}

/// Every item field but `commands`, bit for bit.
pub(super) fn item_head_identical(a: &Item, b: &Item) -> bool {
    a.id == b.id
        && a.origin == b.origin
        && a.parent == b.parent
        && a.children == b.children
        && a.visible == b.visible
        && a.draw_index == b.draw_index
        && a.z_index == b.z_index
        && a.z_relative == b.z_relative
        && a.behind == b.behind
        && a.clip == b.clip
        && a.custom_rect == b.custom_rect
        && a.visibility_layer == b.visibility_layer
        && a.texture_filter == b.texture_filter
        && a.texture_repeat == b.texture_repeat
        && a.material == b.material
        && a.use_parent_material == b.use_parent_material
        && a.content_version == b.content_version
        && bits_eq(&a.xform, &b.xform)
        && bits_eq(&a.modulate, &b.modulate)
        && bits_eq(&a.self_modulate, &b.self_modulate)
        && bits_eq(&a.custom_rect_rect, &b.custom_rect_rect)
        && params_identical(&a.instance_params, &b.instance_params)
        && canvas_group_identical(&a.canvas_group, &b.canvas_group)
        && a.use_identity_transform == b.use_identity_transform
        && match (&a.copy_to_backbuffer, &b.copy_to_backbuffer) {
            (None, None) => true,
            (Some(x), Some(y)) => bits_eq(x, y),
            _ => false,
        }
}

fn canvas_group_identical(a: &Option<CanvasGroup>, b: &Option<CanvasGroup>) -> bool {
    match (a, b) {
        (None, None) => true,
        (Some(x), Some(y)) => {
            x.mode == y.mode
                && bit_eq(x.clear_margin, y.clear_margin)
                && x.fit_empty == y.fit_empty
                && bit_eq(x.fit_margin, y.fit_margin)
                && x.blur_mipmaps == y.blur_mipmaps
        }
        _ => false,
    }
}

fn command_identical(x: &Command, y: &Command) -> bool {
    use Command as C;
    match (x, y) {
        (
            C::Rect { aa, rect, color },
            C::Rect {
                aa: a2,
                rect: r2,
                color: c2,
            },
        ) => aa == a2 && bits_eq(rect, r2) && bits_eq(color, c2),
        (
            C::TextureRect {
                tex,
                tile,
                transpose,
                rect,
                modulate,
            },
            C::TextureRect {
                tex: t2,
                tile: i2,
                transpose: p2,
                rect: r2,
                modulate: m2,
            },
        ) => {
            tex == t2 && tile == i2 && transpose == p2 && bits_eq(rect, r2) && bits_eq(modulate, m2)
        }
        (
            C::TextureRectRegion {
                tex,
                transpose,
                clip_uv,
                rect,
                src,
                modulate,
            },
            C::TextureRectRegion {
                tex: t2,
                transpose: p2,
                clip_uv: c2,
                rect: r2,
                src: s2,
                modulate: m2,
            },
        ) => {
            tex == t2
                && transpose == p2
                && clip_uv == c2
                && bits_eq(rect, r2)
                && bits_eq(src, s2)
                && bits_eq(modulate, m2)
        }
        (
            C::MsdfTextureRectRegion {
                tex,
                outline,
                rect,
                src,
                modulate,
                px_range,
                scale,
            },
            C::MsdfTextureRectRegion {
                tex: t2,
                outline: o2,
                rect: r2,
                src: s2,
                modulate: m2,
                px_range: p2,
                scale: c2,
            },
        ) => {
            tex == t2
                && outline == o2
                && bits_eq(rect, r2)
                && bits_eq(src, s2)
                && bits_eq(modulate, m2)
                && bit_eq(*px_range, *p2)
                && bit_eq(*scale, *c2)
        }
        (
            C::Line {
                aa,
                from,
                to,
                colour,
                width,
            },
            C::Line {
                aa: a2,
                from: f2,
                to: t2,
                colour: c2,
                width: w2,
            },
        ) => {
            aa == a2
                && bits_eq(from, f2)
                && bits_eq(to, t2)
                && bits_eq(colour, c2)
                && bit_eq(*width, *w2)
        }
        (
            C::Polyline {
                aa,
                width,
                points,
                colors,
            },
            C::Polyline {
                aa: a2,
                width: w2,
                points: p2,
                colors: c2,
            },
        )
        | (
            C::Multiline {
                aa,
                width,
                points,
                colors,
            },
            C::Multiline {
                aa: a2,
                width: w2,
                points: p2,
                colors: c2,
            },
        ) => aa == a2 && bit_eq(*width, *w2) && points == p2 && colors == c2,
        (
            C::Circle {
                aa,
                position,
                radius,
                colour,
            },
            C::Circle {
                aa: a2,
                position: p2,
                radius: r2,
                colour: c2,
            },
        ) => aa == a2 && bits_eq(position, p2) && bit_eq(*radius, *r2) && bits_eq(colour, c2),
        (
            C::Primitive {
                tex,
                points,
                colors,
                uvs,
            },
            C::Primitive {
                tex: t2,
                points: p2,
                colors: c2,
                uvs: u2,
            },
        )
        | (
            C::Polygon {
                tex,
                points,
                colors,
                uvs,
            },
            C::Polygon {
                tex: t2,
                points: p2,
                colors: c2,
                uvs: u2,
            },
        ) => tex == t2 && points == p2 && colors == c2 && uvs == u2,
        (
            C::TriangleArray {
                tex,
                count,
                points,
                colors,
                uvs,
                indices,
            },
            C::TriangleArray {
                tex: t2,
                count: n2,
                points: p2,
                colors: c2,
                uvs: u2,
                indices: i2,
            },
        ) => tex == t2 && count == n2 && points == p2 && colors == c2 && uvs == u2 && indices == i2,
        (
            C::NinePatch {
                tex,
                rect,
                source,
                margins,
                x_axis,
                y_axis,
                draw_center,
                modulate,
            },
            C::NinePatch {
                tex: t2,
                rect: r2,
                source: s2,
                margins: g2,
                x_axis: x2,
                y_axis: y2,
                draw_center: d2,
                modulate: m2,
            },
        ) => {
            tex == t2
                && bits_eq(rect, r2)
                && bits_eq(source, s2)
                && bits_eq(margins, g2)
                && x_axis == x2
                && y_axis == y2
                && draw_center == d2
                && bits_eq(modulate, m2)
        }
        (
            C::Mesh {
                mesh,
                tex,
                transform,
                modulate,
            },
            C::Mesh {
                mesh: e2,
                tex: t2,
                transform: f2,
                modulate: m2,
            },
        ) => mesh == e2 && tex == t2 && bits_eq(transform, f2) && bits_eq(modulate, m2),
        (C::SetTransform { transform }, C::SetTransform { transform: t2 }) => {
            bits_eq(transform, t2)
        }
        (C::ClipIgnore { ignore }, C::ClipIgnore { ignore: i2 }) => ignore == i2,
        (
            C::Multimesh { multimesh, tex },
            C::Multimesh {
                multimesh: m2,
                tex: t2,
            },
        ) => multimesh == m2 && tex == t2,
        (
            C::Particles { particles, tex },
            C::Particles {
                particles: p2,
                tex: t2,
            },
        ) => particles == p2 && tex == t2,
        (
            C::Unsupported { name, reason },
            C::Unsupported {
                name: n2,
                reason: r2,
            },
        ) => name == n2 && reason == r2,
        _ => false,
    }
}

/// Two command lists bit for bit (spans address equal arenas, so they compare as positions).
pub(super) fn commands_identical(a: &Commands, b: &Commands) -> bool {
    a.list.len() == b.list.len()
        && a.i32s == b.i32s
        && bits_eq(&a.f32s, &b.f32s)
        && a.list
            .iter()
            .zip(&b.list)
            .all(|(x, y)| command_identical(x, y))
}
