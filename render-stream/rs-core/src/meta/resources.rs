//! Texture, mesh, shader and material metadata checks.

use super::*;

const FILTERS: &[&str] = &[
    "default",
    "nearest",
    "linear",
    "nearest_mipmaps",
    "linear_mipmaps",
    "nearest_mipmaps_anisotropic",
    "linear_mipmaps_anisotropic",
];
const REPEATS: &[&str] = &["default", "disabled", "enabled", "mirror"];

pub(super) fn filter(ck: &Ck, v: Value) -> Option<Filter> {
    ck.one_of(v, FILTERS).map(|i| Filter::ALL[i])
}
pub(super) fn repeat(ck: &Ck, v: Value) -> Option<Repeat> {
    ck.one_of(v, REPEATS).map(|i| Repeat::ALL[i])
}
pub(super) fn origin(ck: &Ck, v: Value) -> Option<Origin> {
    ck.one_of(v, &["created", "root-query", "adopted"])
        .map(|i| Origin::ALL[i])
}
pub(super) fn enum_of<T: Copy>(ck: &Ck, v: Value, all: &[T], name: fn(T) -> &'static str) -> Option<T> {
    let s = ck.string(v)?;
    all.iter().copied().find(|&t| name(t).as_bytes() == s)
}

/// `checkParamEntrySchema`.
pub(super) fn check_param(ck: &mut Ck, p: Value, wherein: &str) -> Result<ParamMeta, Error> {
    let err = |ck: &Ck, d: &str| ck.err("param-entry", format!("a {wherein} param {d}"));
    let Some(f) = ck.fields(p, PARAM_KEYS) else {
        return Err(err(ck, "has the wrong keys"));
    };
    if ck.string(f.at(0)).is_none() {
        return Err(err(ck, "\"name\" is not a string"));
    }
    let Some(name) = ck.owned(f.at(0)) else {
        return Err(err(ck, "\"name\" holds a lone surrogate (unsupported)"));
    };
    let Some(ty) = enum_of(ck, f.at(1), VariantType::ALL, VariantType::as_str) else {
        return Err(err(ck, "has an invalid type"));
    };
    let Some(n) = ck.int_ge(f.at(2), 1) else {
        return Err(err(ck, "\"n\" is not an integer >= 1"));
    };
    let Some(tex) = ck.opt_id1(f.at(3)) else {
        return Err(err(ck, "\"tex\" is neither null nor an integer >= 1"));
    };
    if (ty == VariantType::Rid) != tex.is_some() {
        return Err(err(ck, "\"tex\" must be non-null exactly for type \"rid\""));
    }
    let Some(fo) = ck.uint(f.at(4)) else {
        return Err(err(ck, "\"f\" is not a non-negative integer"));
    };
    Ok(ParamMeta {
        name,
        ty,
        n: n as u64,
        tex,
        f: fo,
    })
}

/// A `canvas2d` global: a param whose type a global can be declared with, one element of it
/// except for `mat2`'s packed array of four (render-stream.md "Canvas 2D").
pub(super) fn check_global(ck: &mut Ck, p: Value) -> Result<ParamMeta, Error> {
    use VariantType::*;
    let g = check_param(ck, p, "globals[]")?;
    let n = match g.ty {
        PackedFloat32Array => 4,
        Bool | Int | Float | Vector2 | Vector2i | Rect2 | Rect2i | Vector3 | Vector3i
        | Transform2d | Vector4 | Vector4i | Basis | Transform3d | Projection | Color | Rid
        | Nil => 1,
        _ => return Err(ck.err("param-entry", "a global has a type no global can have")),
    };
    if g.n != n {
        return Err(ck.err("param-entry", format!("a global's \"n\" is {}, not {n}", g.n)));
    }
    Ok(g)
}

/// The origin of a resource-table entry: "created" below /8, "created" or "adopted" from /8
///.
fn table_origin(ck: &Ck, v: Value) -> Option<Origin> {
    match ck.string(v)? {
        b"created" => Some(Origin::Created),
        b"adopted" => Some(Origin::Adopted),
        _ => None,
    }
}

fn table_origin_message() -> &'static str {
    "\"origin\" must be \"created\" or \"adopted\""
}

/// `adopted_content` of a /8 texture or mesh entry: null or "current"/"creation", non-null exactly
/// when `origin` is "adopted" (self-coded `adoption-entry`).
fn check_adopted_content(
    ck: &Ck,
    v: Value,
    origin: Origin,
    what: &str,
) -> Result<Option<AdoptedContent>, Error> {
    let content = if ck.null(v) {
        None
    } else if let Some(i) = ck.one_of(v, &["current", "creation"]) {
        Some(AdoptedContent::ALL[i])
    } else {
        return Err(ck.schema(format!(
            "a {what} entry's \"adopted_content\" is neither null nor \"current\"/\"creation\""
        )));
    };
    if (origin == Origin::Adopted) != content.is_some() {
        return Err(ck.err(
            "adoption-entry",
            format!(
                "a {what} entry's \"adopted_content\" must be non-null exactly when \"origin\" is \"adopted\""
            ),
        ));
    }
    Ok(content)
}

/// Every `Image.Format` name (render-stream.md "Texture payload"): a /8 texture entry's
/// `source_format` must be one of them.
pub(super) const IMAGE_FORMAT_NAMES: &[&str] = &[
    "L8", "LA8", "R8", "RG8", "RGB8", "RGBA8", "RGBA4444", "RGB565", "RF", "RGF", "RGBF", "RGBAF",
    "RH", "RGH", "RGBH", "RGBAH", "RGBE9995", "DXT1", "DXT3", "DXT5", "RGTC_R", "RGTC_RG",
    "BPTC_RGBA", "BPTC_RGBF", "BPTC_RGBFU", "ETC", "ETC2_R11", "ETC2_R11S", "ETC2_RG11",
    "ETC2_RG11S", "ETC2_RGB8", "ETC2_RGBA8", "ETC2_RGB8A1", "ETC2_RA_AS_RG", "DXT5_RA_AS_RG",
    "ASTC_4x4", "ASTC_4x4_HDR", "ASTC_8x8", "ASTC_8x8_HDR",
];

/// A /9 `variants` array, with /20 optional opacity references, `what` naming
/// the holder in messages; the cross-entry rules are `delivery-entry` (validate.rs).
pub(super) fn check_variants(ck: &mut Ck, v: Value, what: &str) -> Result<Vec<TextureVariant>, Error> {
    let err = |ck: &Ck, d: &str| ck.schema(format!("{what} {d}"));
    let mut variants = Vec::new();
    let Some(list) = ck.arr(v) else {
        return Err(err(ck, "\"variants\" is not an array"));
    };
    for &item in list {
        let has_opacity = ck.has_key(item, "opacity");
        let Some(v) = ck.fields(
            item,
            if has_opacity {
                VARIANT_KEYS_OPACITY
            } else {
                VARIANT_KEYS
            },
        ) else {
            return Err(err(ck, "has a \"variants\" entry with the wrong keys"));
        };
        let Some(encoding) = enum_of(ck, v.at(0), VariantEncoding::ALL, VariantEncoding::as_str)
        else {
            return Err(err(ck, "has a variant with an invalid \"encoding\""));
        };
        let Some(hash) = ck.hash(v.at(1)) else {
            return Err(err(
                ck,
                "has a variant \"hash\" that is not 64 lowercase hex digits",
            ));
        };
        let Some(payload_bytes) = ck.int_ge(v.at(2), 0) else {
            return Err(err(
                ck,
                "has a variant \"payload_bytes\" that is not a non-negative integer",
            ));
        };
        let format = if ck.null(v.at(3)) {
            None
        } else if let Some(s) = ck.owned(v.at(3)) {
            Some(s)
        } else {
            return Err(err(
                ck,
                "has a variant \"format\" that is neither null nor a string",
            ));
        };
        let params = if ck.null(v.at(4)) {
            None
        } else if let Some(s) = ck.owned(v.at(4)) {
            Some(s)
        } else {
            return Err(err(
                ck,
                "has a variant \"params\" that is neither null nor a string",
            ));
        };
        let opacity = if has_opacity {
            if !matches!(
                encoding,
                VariantEncoding::Block
                    | VariantEncoding::Uastc
                    | VariantEncoding::Astc
                    | VariantEncoding::Astc4096
            ) {
                let detail = "opacity is only legal on block, uastc and astc variants";
                return Err(err(ck, detail));
            }
            let value = ck.fields(v.at(5), &["hash", "payload_bytes"])
                .and_then(|f| Some((ck.hash(f.at(0))?, ck.int_ge(f.at(1), 1)? as u64)));
            Some(value.ok_or_else(|| err(ck, "opacity has invalid keys, hash or payload_bytes"))?)
        } else {
            None
        };
        variants.push(TextureVariant {
            opacity,
            encoding,
            hash,
            payload_bytes,
            format,
            params,
        });
    }
    Ok(variants)
}

/// `checkTextureEntrySchema`.
/// A `textures[]` entry, and the `f` of its map shading when it has the `canvas2d` shape.
pub(super) fn check_texture(ck: &mut Ck, t: Value) -> Result<(Texture, Option<u64>), Error> {
    let mut shading_f = None;
    let err = |ck: &Ck, d: &str| ck.schema(format!("a textures[] entry {d}"));
    // at /8 `adopted_content` follows `origin` and
    // `source_format` follows `format`, so the later keys shift by one, then two.

    // render-stream.md "Textures and variants": an optional key, so the key list follows its presence.
    let so = ck.has_key(t, "size_override");
    // render-stream.md "Non-root viewports": a `viewport` entry's "viewport" or a `proxy` entry's
    // "target", in size_override's place (present exactly on its kind, checked below).
    let vk = ck.has_key(t, "viewport");
    let pk = ck.has_key(t, "target");
    let has_pending = ck.has_key(t, "pending");
    let keys = if vk {
        TEXTURE_KEYS_VIEWPORT
    } else if pk {
        TEXTURE_KEYS_PROXY
    } else if so {
        TEXTURE_KEYS_SIZE_OVERRIDE
    } else {
        TEXTURE_KEYS
    };
    let mut pending_keys = Vec::new();
    let keys = if has_pending {
        pending_keys.extend_from_slice(&keys[..15]);
        pending_keys.push("pending");
        pending_keys.extend_from_slice(&keys[15..]);
        pending_keys.as_slice()
    } else {
        keys
    };
    let Some(f) = ck.fields(t, keys) else {
        return Err(err(ck, "has the wrong keys"));
    };
    let Some(id) = ck.id1(f.at(0)) else {
        return Err(err(ck, "\"id\" is not an integer >= 1"));
    };
    let origin = table_origin(ck, f.at(1))
        .ok_or_else(|| err(ck, "\"origin\" must be \"created\" or \"adopted\""))?;
    let adopted_content = check_adopted_content(ck, f.at(2), origin, "textures[]")?;
    let source_format = if ck.null(f.at(9)) {
        None
    } else if let Some(name) = ck
        .owned(f.at(9))
        .filter(|n| IMAGE_FORMAT_NAMES.contains(&&**n))
    {
        Some(name)
    } else {
        return Err(err(
            ck,
            "\"source_format\" is neither null nor an Image format name",
        ));
    };
    let Some(kind) = enum_of(ck, f.at(3), TextureKind::ALL, TextureKind::as_str) else {
        return Err(err(ck, "has an invalid kind"));
    };
    if vk != (kind == TextureKind::Viewport) || pk != (kind == TextureKind::Proxy) {
        return Err(err(
            ck,
            "carries \"viewport\" or \"target\" other than exactly on its kind (render-stream/16)",
        ));
    }
    let Some(status) = enum_of(ck, f.at(4), EntryStatus::ALL, EntryStatus::as_str) else {
        return Err(err(ck, "has an invalid status"));
    };
    let reason = if ck.null(f.at(5)) {
        None
    } else if let Some(r) = ck.one_of_str(f.at(5), TEXTURE_REASONS) {
        Some(r)
    } else {
        return Err(err(
            ck,
            "\"reason\" is neither null nor a valid texture reason",
        ));
    };
    let Some(version) = ck.int_ge(f.at(6), 1) else {
        return Err(err(ck, "\"version\" is not an integer >= 1"));
    };
    let hash = if ck.null(f.at(7)) {
        None
    } else if let Some(h) = ck.hash(f.at(7)) {
        Some(h)
    } else {
        return Err(err(
            ck,
            "\"hash\" is neither null nor 64 lowercase hex digits",
        ));
    };
    let format = if ck.null(f.at(8)) {
        None
    } else if let Some(s) = ck.owned(f.at(8)) {
        Some(s)
    } else {
        return Err(err(ck, "\"format\" is neither null nor a string"));
    };
    let Some(width) = ck.int_ge(f.at(10), 0) else {
        return Err(err(ck, "\"width\" is not a non-negative integer"));
    };
    let Some(height) = ck.int_ge(f.at(11), 0) else {
        return Err(err(ck, "\"height\" is not a non-negative integer"));
    };
    let Some(mipmaps) = ck.boolean(f.at(12)) else {
        return Err(err(ck, "\"mipmaps\" is not a boolean"));
    };
    let Some(payload_bytes) = ck.int_ge(f.at(13), 0) else {
        return Err(err(ck, "\"payload_bytes\" is not a non-negative integer"));
    };
    // render-stream.md "Textures and variants": variants is an array of five-key objects; the
    // cross-entry rules are `delivery-entry` (validate.rs).
    let variants = check_variants(ck, f.at(14), "a textures[] entry")?;
    let mut cs = 1;
    let mut pending = PendingVariants::NONE;
    if has_pending {
        let Some(names) = ck.string(f.at(15)).and_then(PendingVariants::parse) else {
            return Err(err(
                ck,
                "\"pending\" must be \"astc\", \"astc4096\" or \"astc,astc4096\"",
            ));
        };
        pending = names;
        cs += 1;
    }
    let mut size_override = None;
    if so {
        let pair = ck.arr(f.at(14 + cs)).and_then(|a| match a {
            &[w, h] => Some((
                ck.int(w).filter(|x| (1..=SIZE_OVERRIDE_MAX).contains(x))?,
                ck.int(h).filter(|x| (1..=SIZE_OVERRIDE_MAX).contains(x))?,
            )),
            _ => None,
        });
        let Some((w, h)) = pair else {
            return Err(err(ck, "\"size_override\" is not two integers in 1..16384"));
        };
        size_override = Some([w as u32, h as u32]);
        cs += 1;
    }
    let (mut viewport, mut target) = (None, None);
    if vk {
        let Some(v) = ck.id1(f.at(14 + cs)) else {
            return Err(err(ck, "\"viewport\" is not an integer >= 1"));
        };
        viewport = Some(v);
        cs += 1;
    } else if pk {
        let Some(v) = ck.opt_id1(f.at(14 + cs)) else {
            return Err(err(ck, "\"target\" is neither null nor an integer >= 1"));
        };
        target = v;
        cs += 1;
    }
    let canvas = if ck.null(f.at(14 + cs)) {
        None
    } else {
        // The long shape is the `canvas2d` one; which shape the session takes is the validator's.
        let long = ck.has_key(f.at(14 + cs), "normal");
        let keys = if long {
            CANVAS_TEXTURE_KEYS_MAPS
        } else {
            CANVAS_TEXTURE_KEYS
        };
        let Some(c) = ck.fields(f.at(14 + cs), keys) else {
            return Err(err(ck, "\"canvas\" has the wrong keys"));
        };
        let Some(diffuse) = ck.opt_id1(c.at(0)) else {
            return Err(err(
                ck,
                "\"canvas.diffuse\" is neither null nor an integer >= 1",
            ));
        };
        let Some(filter) = filter(ck, c.at(1)) else {
            return Err(err(ck, "\"canvas.filter\" is invalid"));
        };
        let Some(repeat) = repeat(ck, c.at(2)) else {
            return Err(err(ck, "\"canvas.repeat\" is invalid"));
        };
        let maps = if long {
            let (Some(normal), Some(specular), Some(fo)) =
                (ck.opt_id1(c.at(3)), ck.opt_id1(c.at(4)), ck.uint(c.at(5)))
            else {
                return Err(err(ck, "\"canvas\" has an invalid \"normal\", \"specular\" or \"f\""));
            };
            shading_f = Some(fo);
            Some(CanvasMaps {
                normal,
                specular,
                specular_shininess: [0.0; 4],
            })
        } else {
            None
        };
        Some(CanvasTexture {
            diffuse,
            filter,
            repeat,
            maps,
        })
    };
    let texture = Texture {
        id,
        origin,
        adopted_content,
        kind,
        status,
        reason,
        version,
        hash,
        format,
        source_format,
        width,
        height,
        mipmaps,
        payload_bytes,
        variants,
        pending,
        size_override,
        viewport,
        target,
        canvas,
    };
    Ok((texture, shading_f))
}

/// `checkMeshEntrySchema` (with `checkMeshSurfaceSchema`).
pub(super) fn check_mesh(ck: &mut Ck, m: Value) -> Result<MeshMeta, Error> {
    let err = |ck: &Ck, d: &str| ck.schema(format!("a meshes[] entry {d}"));

    let keys = MESH_KEYS;
    let Some(f) = ck.fields(m, keys) else {
        return Err(err(ck, "has the wrong keys"));
    };
    let Some(id) = ck.id1(f.at(0)) else {
        return Err(err(ck, "\"id\" is not an integer >= 1"));
    };
    let origin = table_origin(ck, f.at(1))
        .ok_or_else(|| err(ck, "\"origin\" must be \"created\" or \"adopted\""))?;
    let adopted_content = check_adopted_content(ck, f.at(2), origin, "meshes[]")?;
    let Some(status) = enum_of(ck, f.at(3), EntryStatus::ALL, EntryStatus::as_str) else {
        return Err(err(ck, "has an invalid status"));
    };
    let reason = if ck.null(f.at(4)) {
        None
    } else if let Some(r) = ck.one_of_str(f.at(4), MESH_REASONS) {
        Some(r)
    } else {
        return Err(err(
            ck,
            "\"reason\" is neither null nor a valid mesh reason",
        ));
    };
    let Some(version) = ck.int_ge(f.at(5), 1) else {
        return Err(err(ck, "\"version\" is not an integer >= 1"));
    };
    let fo = if ck.null(f.at(6)) {
        None
    } else if let Some(x) = ck.uint(f.at(6)) {
        Some(x)
    } else {
        return Err(err(ck, "\"f\" is neither null nor a non-negative integer"));
    };
    let u8_offset = if ck.null(f.at(7)) {
        None
    } else if let Some(x) = ck.uint(f.at(7)) {
        Some(x)
    } else {
        return Err(err(ck, "\"u8\" is neither null nor a non-negative integer"));
    };
    let Some(surfs) = ck.arr(f.at(8)) else {
        return Err(err(ck, "\"surfaces\" is not an array"));
    };
    let mut surfaces = Vec::with_capacity(surfs.len());
    for &s in surfs {
        let serr = |ck: &Ck, d: &str| ck.schema(format!("a meshes[].surfaces[] entry {d}"));
        let Some(sf) = ck.fields(s, MESH_SURFACE_KEYS) else {
            return Err(serr(ck, "has the wrong keys"));
        };
        // /11: a dynamic surface's hash is null (render-stream.md "Meshes").
        let hash = if ck.null(sf.at(0)) {
            None
        } else if let Some(h) = ck.hash(sf.at(0)) {
            Some(h)
        } else {
            return Err(serr(
                ck,
                "\"hash\" is neither null nor 64 lowercase hex digits",
            ));
        };
        let Some(payload_bytes) = ck.int_ge(sf.at(1), 1) else {
            return Err(serr(ck, "\"payload_bytes\" is not an integer >= 1"));
        };
        let Some(primitive) = enum_of(ck, sf.at(2), Primitive::ALL, Primitive::as_str) else {
            return Err(serr(ck, "has an invalid primitive"));
        };
        let Some(format) = ck.int(sf.at(3)) else {
            return Err(serr(ck, "\"format\" is not an integer"));
        };
        let Some(vertex_count) = ck.int_ge(sf.at(4), 0) else {
            return Err(serr(ck, "\"vertex_count\" is not a non-negative integer"));
        };
        let Some(index_count) = ck.int_ge(sf.at(5), 0) else {
            return Err(serr(ck, "\"index_count\" is not a non-negative integer"));
        };
        surfaces.push(MeshSurface {
            hash,
            body_sha256: None,
            payload_bytes,
            primitive,
            format,
            vertex_count,
            index_count,
        });
    }
    Ok(MeshMeta {
        id,
        origin,
        adopted_content,
        status,
        reason,
        version,
        f: fo,
        u8: u8_offset,
        surfaces,
    })
}

/// `checkShaderEntrySchema` (self-coded `shader-entry`).
pub(super) fn check_shader(ck: &mut Ck, s: Value) -> Result<Shader, Error> {
    let err = |ck: &Ck, d: &str| ck.err("shader-entry", format!("a shaders[] entry {d}"));
    let Some(f) = ck.fields(s, SHADER_KEYS) else {
        return Err(err(ck, "has the wrong keys"));
    };
    let Some(id) = ck.id1(f.at(0)) else {
        return Err(err(ck, "\"id\" is not an integer >= 1"));
    };
    let Some(origin) = table_origin(ck, f.at(1)) else {
        return Err(err(ck, table_origin_message()));
    };
    let Some(status) = ck.one_of(f.at(2), &["ok", "unsupported"]) else {
        return Err(err(ck, "has an invalid status"));
    };
    let status = if status == 0 {
        EntryStatus::Ok
    } else {
        EntryStatus::Unsupported
    };
    let reason = if ck.null(f.at(3)) {
        None
    } else if let Some(r) = ck.one_of_str(f.at(3), SHADER_REASONS) {
        Some(r)
    } else {
        return Err(err(
            ck,
            "\"reason\" is neither null nor a valid shader reason",
        ));
    };
    if (status == EntryStatus::Ok) != reason.is_none() {
        return Err(err(ck, "\"reason\" must be null exactly for status \"ok\""));
    }
    let adopt_include = reason == Some("shader-adopt-include");
    if adopt_include && (origin != Origin::Adopted) {
        return Err(err(
            ck,
            "\"reason\" \"shader-adopt-include\" needs render-stream/8, origin \"adopted\" and no code",
        ));
    }
    let Some(version) = ck.int_ge(f.at(4), 1) else {
        return Err(err(ck, "\"version\" is not an integer >= 1"));
    };
    let mode = if ck.null(f.at(5)) {
        None
    } else if let Some(m) = enum_of(ck, f.at(5), ShaderMode::ALL, ShaderMode::as_str) {
        Some(m)
    } else {
        return Err(err(ck, "\"mode\" is neither null nor a valid shader mode"));
    };
    let source = if ck.null(f.at(6)) {
        None
    } else if let Some(m) = enum_of(ck, f.at(6), ShaderSource::ALL, ShaderSource::as_str) {
        Some(m)
    } else {
        return Err(err(
            ck,
            "\"source\" is neither null nor a valid shader source",
        ));
    };
    if mode.is_none() != source.is_none() {
        return Err(err(
            ck,
            "\"mode\" and \"source\" must be null together (no code yet)",
        ));
    }
    let hash = if ck.null(f.at(7)) {
        None
    } else if let Some(h) = ck.hash(f.at(7)) {
        Some(h)
    } else {
        return Err(err(
            ck,
            "\"hash\" is neither null nor 64 lowercase hex digits",
        ));
    };
    let Some(payload_bytes) = ck.int_ge(f.at(8), 0) else {
        return Err(err(ck, "\"payload_bytes\" is not a non-negative integer"));
    };
    if adopt_include && hash.is_some() {
        return Err(err(
            ck,
            "\"reason\" \"shader-adopt-include\" needs render-stream/8, origin \"adopted\" and no code",
        ));
    }
    let builtin_kind = ck.doc.get(f.at(9), "kind").and_then(|k| ck.string(k));
    let mut process = None;
    let builtin = if ck.null(f.at(9)) {
        None
    } else if builtin_kind == Some(b"particle_process_material") {
        // the kind is /12's only (below, `meta-schema`), and only on a
        // `particles`-mode shader (`builtin-entry`).
        let b = check_process_builtin(ck, f.at(9))?;
        if mode != Some(ShaderMode::Particles) {
            return Err(ck.err(
                "builtin-entry",
                "a \"particle_process_material\" builtin on a shader whose mode is not \"particles\"",
            ));
        }
        process = Some(b);
        None
    } else {
        let b = (|| {
            let b = ck.fields(f.at(9), BUILTIN_KEYS)?;
            if ck.string(b.at(0)) != Some(b"canvas_item_material") {
                return None;
            }
            Some(Builtin {
                blend_mode: enum_of(ck, b.at(1), BlendMode::ALL, BlendMode::as_str)?,
                light_mode: enum_of(ck, b.at(2), LightMode::ALL, LightMode::as_str)?,
                particles_animation: ck.boolean(b.at(3))?,
            })
        })();
        let Some(b) = b else {
            return Err(err(
                ck,
                "\"builtin\" has the wrong keys or an invalid field",
            ));
        };
        Some(b)
    };
    let uses_v = ck.arr(f.at(10));
    let uses: Option<Vec<ShaderUse>> = uses_v.and_then(|a| {
        a.iter()
            .map(|&u| enum_of(ck, u, ShaderUse::ALL, ShaderUse::as_str))
            .collect()
    });
    let Some(uses) = uses else {
        return Err(err(ck, "\"uses\" is not an array of valid shader uses"));
    };
    if !ck.sorted_strings(uses_v.unwrap()) {
        return Err(err(ck, "\"uses\" is not sorted ascending"));
    }
    let Some(dts) = ck.arr(f.at(11)) else {
        return Err(err(ck, "\"default_textures\" is not an array"));
    };
    let mut default_textures = Vec::with_capacity(dts.len());
    let mut last: Option<(&[u8], i64)> = None;
    for &d in dts {
        let entry = (|| {
            let df = ck.fields(d, DEFAULT_TEXTURE_KEYS)?;
            let name = ck.string(df.at(0))?;
            let index = ck.int_ge(df.at(1), 0)?;
            let tex = ck.id1(df.at(2))?;
            Some((name, index, tex, df.at(0)))
        })();
        let Some((name, index, tex, name_v)) = entry else {
            return Err(err(
                ck,
                "a \"default_textures\" entry has the wrong keys or an invalid field",
            ));
        };
        if let Some((ln, li)) = last {
            let c = js_cmp(ln, name);
            if !(c == Ordering::Less || (c == Ordering::Equal && li < index)) {
                return Err(err(
                    ck,
                    "\"default_textures\" is not sorted strictly ascending by (name, index)",
                ));
            }
        }
        last = Some((name, index));
        let Some(name) = ck.owned(name_v) else {
            return Err(err(
                ck,
                "a \"default_textures\" name holds a lone surrogate (unsupported)",
            ));
        };
        default_textures.push(DefaultTexture { name, index, tex });
    }
    Ok(Shader {
        id,
        origin,
        status,
        reason,
        version,
        mode,
        source,
        hash,
        payload_bytes,
        builtin,
        process,
        uses,
        default_textures,
    })
}

/// `checkMaterialEntrySchema` (self-coded `material-entry`).
pub(super) fn check_material(
    ck: &mut Ck,
    m: Value,
    params: &mut Vec<ParamMeta>,
) -> Result<MaterialMeta, Error> {
    let err = |ck: &Ck, d: &str| ck.err("material-entry", format!("a materials[] entry {d}"));
    let Some(f) = ck.fields(m, MATERIAL_KEYS) else {
        return Err(err(ck, "has the wrong keys"));
    };
    let Some(id) = ck.id1(f.at(0)) else {
        return Err(err(ck, "\"id\" is not an integer >= 1"));
    };
    let Some(origin) = table_origin(ck, f.at(1)) else {
        return Err(err(ck, table_origin_message()));
    };
    let Some(status) = ck.one_of(f.at(2), &["ok", "unsupported"]) else {
        return Err(err(ck, "has an invalid status"));
    };
    let status = if status == 0 {
        EntryStatus::Ok
    } else {
        EntryStatus::Unsupported
    };
    let reason = if ck.null(f.at(3)) {
        None
    } else if let Some(r) = ck.one_of_str(f.at(3), MATERIAL_REASONS) {
        Some(r)
    } else {
        return Err(err(
            ck,
            "\"reason\" is neither null nor a valid material reason",
        ));
    };
    if (status == EntryStatus::Ok) != reason.is_none() {
        return Err(err(ck, "\"reason\" must be null exactly for status \"ok\""));
    }
    let Some(version) = ck.int_ge(f.at(4), 1) else {
        return Err(err(ck, "\"version\" is not an integer >= 1"));
    };
    let Some(shader) = ck.opt_id1(f.at(5)) else {
        return Err(err(ck, "\"shader\" is neither null nor an integer >= 1"));
    };
    let Some(ps) = ck.arr(f.at(6)) else {
        return Err(err(ck, "\"params\" is not an array"));
    };
    let start = params.len() as u32;
    for (k, &p) in ps.iter().enumerate() {
        let pm = check_param(ck, p, "materials[]")?;
        if k > 0
            && js_cmp(params.last().unwrap().name.as_bytes(), pm.name.as_bytes()) != Ordering::Less
        {
            return Err(err(
                ck,
                "\"params\" is not sorted strictly ascending by name",
            ));
        }
        params.push(pm);
    }
    Ok(MaterialMeta {
        id,
        origin,
        status,
        reason,
        version,
        shader,
        params: Rng {
            start,
            end: params.len() as u32,
        },
    })
}
