//! Resource, end, hint and preview record checks.

use super::*;

// ------------------------------------------------------------------------------------- resource, end

pub(super) fn check_resource(
    ck: &mut Ck,
    meta: Value,
    blocks: &mut Vec<BlockDesc>,
) -> Result<ResourceMeta, Error> {
    let Some(f) = ck.fields(meta, RESOURCE_KEYS) else {
        return Err(ck.schema("resource has the wrong top-level keys or order"));
    };
    let Some(hash) = ck.hash(f.at(1)) else {
        return Err(ck.schema("\"hash\" is not 64 lowercase hex digits"));
    };
    let Some(bytes) = ck.int_ge(f.at(2), 1) else {
        return Err(ck.schema("\"bytes\" is not an integer >= 1"));
    };
    // checkBlocksField, then the one-u8-block rule.
    blocks.clear();
    let Some(a) = ck.arr(f.at(3)) else {
        return Err(ck.schema("\"blocks\" is not an array"));
    };
    let mut first_name = None;
    for &entry in a {
        let Some(bf) = ck.fields(entry, BLOCK_KEYS) else {
            return Err(ck.schema("a blocks[] entry has the wrong keys"));
        };
        let ty = ck.string(bf.at(1)).and_then(BlockType::parse);
        match (ck.string(bf.at(0)), ty, ck.uint(bf.at(2))) {
            (Some(name), Some(ty), Some(count)) => {
                blocks.push(BlockDesc { ty, count });
                first_name.get_or_insert(name);
            }
            _ => return Err(ck.schema("a blocks[] entry has an invalid field")),
        }
    }
    if blocks.len() != 1
        || first_name != Some(b"payload".as_slice())
        || blocks[0].ty != BlockType::U8
    {
        return Err(ck.schema("\"blocks\" must be exactly one u8 block named \"payload\""));
    }
    if blocks[0].count as i64 != bytes || blocks[0].count > i64::MAX as u64 {
        return Err(ck.schema("the payload block's count disagrees with \"bytes\""));
    }
    Ok(ResourceMeta { hash, bytes })
}

pub(super) fn check_end(ck: &mut Ck, meta: Value, blocks: &mut Vec<BlockDesc>) -> Result<EndMeta, Error> {
    blocks.clear();
    let Some(f) = ck.fields(meta, END_KEYS) else {
        return Err(ck.schema("end has the wrong top-level keys or order"));
    };
    let Some(transactions) = ck.int_ge(f.at(1), 0) else {
        return Err(ck.schema("\"transactions\" is not a non-negative integer"));
    };
    let Some(reason) = ck.one_of_str(f.at(2), &["shutdown", "disarm"]) else {
        return Err(ck.schema(format!("unknown reason {}", lossy(ck, f.at(2)))));
    };
    let stats = (|| {
        let s = ck.fields(f.at(3), STATS_KEYS)?;
        let mut out = [0i64; 9];
        for (k, o) in out.iter_mut().enumerate() {
            *o = ck.int(s.at(k))?;
        }
        Some(out)
    })();
    let Some(stats) = stats else {
        return Err(ck.schema("\"stats\" has the wrong keys or a non-integer field"));
    };
    if !ck.arr(f.at(4)).is_some_and(|a| a.is_empty()) {
        return Err(ck.schema("\"blocks\" must be an empty array for an end record"));
    }
    Ok(EndMeta {
        transactions,
        reason,
        stats,
    })
}

// ------------------------------------------------------------------------------------- hints

const RESOURCE_HINT_KEYS: &[&str] = &[
    "type",
    "hash",
    "kind",
    "format",
    "source_format",
    "width",
    "height",
    "mipmaps",
    "payload_bytes",
    "variants",
    "path",
    "cause",
    "priority",
    "blocks",
];
const RESOURCE_UNHINT_KEYS: &[&str] = &["type", "hash", "blocks"];

/// `checkResourceHintSchema` (render-stream.md "Resource hint and unhint records"; every failure is `meta-schema`).
pub(super) fn check_resource_hint(
    ck: &mut Ck,
    meta: Value,
    blocks: &mut Vec<BlockDesc>,
) -> Result<ResourceHint, Error> {
    blocks.clear();
    let Some(f) = ck.fields(meta, RESOURCE_HINT_KEYS) else {
        return Err(ck.schema("resource_hint has the wrong top-level keys or order"));
    };
    let Some(hash) = ck.hash(f.at(1)) else {
        return Err(ck.schema("\"hash\" is not 64 lowercase hex digits"));
    };
    if ck.string(f.at(2)) != Some(b"texture".as_slice()) {
        return Err(ck.schema("\"kind\" is not \"texture\""));
    }
    let Some(format) = ck.owned(f.at(3)) else {
        return Err(ck.schema("\"format\" is not a string"));
    };
    let source_format = if ck.null(f.at(4)) {
        None
    } else if let Some(name) = ck
        .owned(f.at(4))
        .filter(|n| IMAGE_FORMAT_NAMES.contains(&&**n))
    {
        Some(name)
    } else {
        return Err(ck.schema("\"source_format\" is neither null nor an Image format name"));
    };
    let Some(width) = ck.int_ge(f.at(5), 1) else {
        return Err(ck.schema("\"width\" is not an integer >= 1"));
    };
    let Some(height) = ck.int_ge(f.at(6), 1) else {
        return Err(ck.schema("\"height\" is not an integer >= 1"));
    };
    let Some(mipmaps) = ck.boolean(f.at(7)) else {
        return Err(ck.schema("\"mipmaps\" is not a boolean"));
    };
    let Some(payload_bytes) = ck.int_ge(f.at(8), 1) else {
        return Err(ck.schema("\"payload_bytes\" is not an integer >= 1"));
    };
    let variants = check_variants(ck, f.at(9), "resource_hint")?;
    // /9's order rule (sorted by encoding, at most one each) and a variant's payload_bytes >= 1.
    let mut previous: Option<usize> = None;
    for v in &variants {
        let order = VariantEncoding::ALL
            .iter()
            .position(|&e| e == v.encoding)
            .unwrap();
        if previous.is_some_and(|p| order <= p) || v.payload_bytes < 1 || v.hash == hash {
            return Err(ck.schema(format!(
                "resource_hint's variants are not sorted by encoding with at most one each, a {} variant has payload_bytes 0, or repeats the hint's hash",
                v.encoding.as_str()
            )));
        }
        previous = Some(order);
    }
    let path = if ck.null(f.at(10)) {
        None
    } else if let Some(p) = ck.owned(f.at(10)).filter(|p| !p.is_empty()) {
        Some(p)
    } else {
        return Err(ck.schema("\"path\" is neither null nor a non-empty string"));
    };
    let Some(cause) = enum_of(ck, f.at(11), HintCause::ALL, HintCause::as_str) else {
        return Err(ck.schema(format!("unknown cause {}", lossy(ck, f.at(11)))));
    };
    let Some(priority) = ck.int_ge(f.at(12), 0) else {
        return Err(ck.schema("\"priority\" is not a non-negative integer"));
    };
    if !ck.arr(f.at(13)).is_some_and(|a| a.is_empty()) {
        return Err(ck.schema("\"blocks\" must be an empty array for a resource_hint record"));
    }
    Ok(ResourceHint {
        hash,
        format,
        source_format,
        width,
        height,
        mipmaps,
        payload_bytes,
        variants,
        path,
        cause,
        priority,
    })
}

/// `checkResourceUnhintSchema` (render-stream.md "Resource hint and unhint records").
pub(super) fn check_resource_unhint(
    ck: &mut Ck,
    meta: Value,
    blocks: &mut Vec<BlockDesc>,
) -> Result<Hash, Error> {
    blocks.clear();
    let Some(f) = ck.fields(meta, RESOURCE_UNHINT_KEYS) else {
        return Err(ck.schema("resource_unhint has the wrong top-level keys or order"));
    };
    let Some(hash) = ck.hash(f.at(1)) else {
        return Err(ck.schema("\"hash\" is not 64 lowercase hex digits"));
    };
    if !ck.arr(f.at(2)).is_some_and(|a| a.is_empty()) {
        return Err(ck.schema("\"blocks\" must be an empty array for a resource_unhint record"));
    }
    Ok(hash)
}

/// Source is [sx0, sy0, sx1, sy1]. Order endpoints, round outwards, and intersect with logical bounds.
/// Empty intersections or non-finite source rectangles have no region key.
pub fn preview_region_key(source: [f64; 4], logical_size: [u32; 2]) -> Option<PreviewRegion> {
    if source.iter().any(|n| !n.is_finite()) { return None; }
    let [sx0, sy0, sx1, sy1] = source;
    let x = sx0.min(sx1).floor().clamp(0., logical_size[0] as f64) as u32;
    let y = sy0.min(sy1).floor().clamp(0., logical_size[1] as f64) as u32;
    let right = sx0.max(sx1).ceil().clamp(0., logical_size[0] as f64) as u32;
    let bottom = sy0.max(sy1).ceil().clamp(0., logical_size[1] as f64) as u32;
    (right > x && bottom > y).then_some([x, y, right - x, bottom - y])
}

pub(super) fn check_loading_preview(ck: &mut Ck, meta: Value, blocks: &mut Vec<BlockDesc>) -> Result<LoadingPreview, Error> {
    let Some(f) = ck.fields(meta, &["type", "hash", "region", "width", "height", "blocks"]) else {
        return Err(ck.schema("loading_preview has the wrong keys or order"));
    };
    let hash = ck.hash(f.at(1)).ok_or_else(|| ck.schema("invalid preview hash"))?;
    let region = if ck.null(f.at(2)) { None } else {
        let a = ck.arr(f.at(2)).filter(|a| a.len() == 4)
            .ok_or_else(|| ck.schema("invalid preview region"))?;
        let mut r = [0u32; 4];
        for i in 0..4 {
            let n = ck.int(a[i]).filter(|n| *n >= if i < 2 { 0 } else { 1 })
                .ok_or_else(|| ck.schema("invalid preview region integer"))?;
            r[i] = u32::try_from(n).map_err(|_| Error::new("preview-region", "region exceeds logical texture bounds"))?;
        }
        Some(r)
    };
    let width = ck.int(f.at(3)).filter(|n| (1..=64).contains(n)).ok_or_else(|| ck.schema("invalid preview width"))? as u32;
    let height = ck.int(f.at(4)).filter(|n| (1..=64).contains(n)).ok_or_else(|| ck.schema("invalid preview height"))? as u32;
    let a = ck.arr(f.at(5)).filter(|a| a.len() == 1).ok_or_else(|| ck.schema("preview requires one block"))?;
    let b = ck.fields(a[0], BLOCK_KEYS).ok_or_else(|| ck.schema("invalid preview block keys"))?;
    if ck.string(b.at(0)) != Some(b"rgba8") || ck.string(b.at(1)) != Some(b"u8") {
        return Err(ck.schema("preview requires rgba8 u8 block"));
    }
    let count = ck.uint(b.at(2)).ok_or_else(|| ck.schema("invalid preview count"))?;
    if count != u64::from(width * height * 4) {
        return Err(Error::new("preview-length", "preview count differs from width*height*4"));
    }
    blocks.clear();
    blocks.push(BlockDesc { ty: BlockType::U8, count });
    Ok(LoadingPreview { hash, region, width, height, rgba: Vec::new() })
}
