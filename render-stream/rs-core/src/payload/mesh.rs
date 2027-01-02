//! Mesh payload sizing and decoding.

use super::{err, payload_meta, GRM1_MAGIC};
use crate::state::Primitive;
use crate::wire::{le_f32, le_u32, Error};

// ------------------------------------------------------------------------------------- GRM1

pub const ARRAY_FORMAT_COLOR: i64 = 1 << 3;
pub const ARRAY_FORMAT_TEX_UV: i64 = 1 << 4;
pub const ARRAY_FORMAT_BONES: i64 = 1 << 10;
pub const ARRAY_FORMAT_WEIGHTS: i64 = 1 << 11;
pub const ARRAY_FORMAT_INDEX: i64 = 1 << 12;
pub const ARRAY_FLAG_USE_8_BONE_WEIGHTS: i64 = 1 << 27;

/// JavaScript's `ToInt32` view of an integer-valued format (`format & bit` in the TypeScript).
fn js_bits(format: i64) -> i64 {
    format as i32 as i64
}

/// `expectedMeshBufferBytes()`: (vertex, attribute, skin, index) byte lengths.
pub fn expected_mesh_buffer_bytes(format: i64, vertex_count: i64, index_count: i64) -> [u128; 4] {
    if (0..1 << 31).contains(&vertex_count) && (0..1 << 31).contains(&index_count) {
        // W13p: the same lengths in 64-bit arithmetic (no product can reach 2^38), which wasm32
        // does natively where u128 products are library calls.
        return expected_mesh_buffer_bytes_u64(js_bits(format), vertex_count as u64, index_count as u64)
            .map(|x| x as u128);
    }
    let n = vertex_count as u128;
    let f = js_bits(format);
    let vertex = 8 * n;
    let attribute = n
        * ((if f & ARRAY_FORMAT_COLOR != 0 { 4 } else { 0 })
            + (if f & ARRAY_FORMAT_TEX_UV != 0 { 8 } else { 0 }));
    let skinned = f & ARRAY_FORMAT_BONES != 0 && f & ARRAY_FORMAT_WEIGHTS != 0;
    let skin = if skinned {
        n * (if f & ARRAY_FLAG_USE_8_BONE_WEIGHTS != 0 {
            32
        } else {
            16
        })
    } else {
        0
    };
    let index = if index_count == 0 {
        0
    } else {
        index_count as u128 * (if vertex_count <= 65536 { 2 } else { 4 })
    };
    [vertex, attribute, skin, index]
}

/// [`expected_mesh_buffer_bytes`] for counts below 2^31 (`f` is `js_bits(format)`).
#[inline]
fn expected_mesh_buffer_bytes_u64(f: i64, n: u64, index_count: u64) -> [u64; 4] {
    let vertex = 8 * n;
    let attribute = n
        * ((if f & ARRAY_FORMAT_COLOR != 0 { 4 } else { 0 })
            + (if f & ARRAY_FORMAT_TEX_UV != 0 { 8 } else { 0 }));
    let skinned = f & ARRAY_FORMAT_BONES != 0 && f & ARRAY_FORMAT_WEIGHTS != 0;
    let skin = if skinned {
        n * (if f & ARRAY_FLAG_USE_8_BONE_WEIGHTS != 0 {
            32
        } else {
            16
        })
    } else {
        0
    };
    let index = if index_count == 0 {
        0
    } else {
        index_count * (if n <= 65536 { 2 } else { 4 })
    };
    [vertex, attribute, skin, index]
}

#[derive(Clone, Debug, PartialEq)]
pub struct MeshPayload<'a> {
    pub primitive: Primitive,
    pub format: i64,
    pub vertex_count: i64,
    pub index_count: i64,
    pub aabb: [f32; 6],
    pub uv_scale: [f32; 4],
    pub vertex_data: &'a [u8],
    pub attribute_data: &'a [u8],
    pub skin_data: &'a [u8],
    pub index_data: &'a [u8],
}

/// `decodeMeshPayload()`.
pub fn decode_mesh(bytes: &[u8]) -> Result<MeshPayload<'_>, Error> {
    if bytes.len() < 8 || bytes[..8] != GRM1_MAGIC {
        return Err(err(
            "payload-magic",
            "the first 8 bytes are not the GRM1 magic",
        ));
    }
    if bytes.len() < 12 {
        return Err(err(
            "payload-length",
            "the payload ends inside the meta_len prefix",
        ));
    }
    let meta_len = le_u32(bytes, 8) as usize;
    if bytes.len() < 52 || meta_len > bytes.len() - 52 {
        return Err(err(
            "payload-length",
            "meta_len and the geometry block run past the end of the payload",
        ));
    }
    let (primitive, format, vertex_count, index_count, lens) =
        payload_meta(&bytes[12..12 + meta_len], |ck, v| {
            let f = ck.fields(
                v,
                &[
                    "type",
                    "primitive",
                    "format",
                    "vertex_count",
                    "index_count",
                    "vertex_bytes",
                    "attribute_bytes",
                    "skin_bytes",
                    "index_bytes",
                ],
            )?;
            if ck.string(f.at(0)) != Some(b"mesh-surface") {
                return None;
            }
            let p = ck.string(f.at(1))?;
            let primitive = Primitive::ALL
                .iter()
                .copied()
                .find(|x| x.as_str().as_bytes() == p)?;
            let format = ck.int(f.at(2))?;
            let vc = ck.int_ge(f.at(3), 0)?;
            let ic = ck.int_ge(f.at(4), 0)?;
            let mut lens = [0i64; 4];
            for (k, l) in lens.iter_mut().enumerate() {
                *l = ck.int_ge(f.at(5 + k), 0)?;
            }
            Some((primitive, format, vc, ic, lens))
        })?;
    let geo = 12 + meta_len;
    let mut aabb = [0f32; 6];
    for (k, a) in aabb.iter_mut().enumerate() {
        *a = le_f32(bytes, geo + 4 * k);
    }
    let mut uv_scale = [0f32; 4];
    for (k, u) in uv_scale.iter_mut().enumerate() {
        *u = le_f32(bytes, geo + 24 + 4 * k);
    }
    let data_at = geo + 40;
    let declared: u128 = lens.iter().map(|&l| l as u128).sum();
    if data_at as u128 + declared != bytes.len() as u128 {
        return Err(err(
            "payload-length",
            "the trailing bytes do not equal vertex_bytes+attribute_bytes+skin_bytes+index_bytes",
        ));
    }
    let expected = expected_mesh_buffer_bytes(format, vertex_count, index_count);
    if (0..4).any(|k| expected[k] != lens[k] as u128) {
        return Err(err(
            "payload-size",
            format!(
                "buffer lengths ({}, {}, {}, {}) disagree with the shape computed from format/vertex_count/index_count ({}, {}, {}, {})",
                lens[0], lens[1], lens[2], lens[3], expected[0], expected[1], expected[2], expected[3]
            ),
        ));
    }
    let mut p = data_at;
    let mut take = |n: i64| {
        let s = &bytes[p..p + n as usize];
        p += n as usize;
        s
    };
    let vertex_data = take(lens[0]);
    let attribute_data = take(lens[1]);
    let skin_data = take(lens[2]);
    let index_data = take(lens[3]);
    Ok(MeshPayload {
        primitive,
        format,
        vertex_count,
        index_count,
        aabb,
        uv_scale,
        vertex_data,
        attribute_data,
        skin_data,
        index_data,
    })
}

/// render-stream.md "Meshes": a dynamic surface's body length (40 bytes of geometry, then
/// the vertex, attribute, skin and index bytes), from its shape alone.
pub fn mesh_body_bytes(format: i64, vertex_count: i64, index_count: i64) -> u128 {
    40 + expected_mesh_buffer_bytes(format, vertex_count, index_count)
        .iter()
        .sum::<u128>()
}

/// A /11 dynamic surface's body (a `render-stream-mesh/1` payload without its first 12 bytes and
/// its meta), split like [`decode_mesh`] by the surface's shape: `payload-size` when its length
/// disagrees with that shape.
pub fn decode_mesh_body(
    bytes: &[u8],
    primitive: Primitive,
    format: i64,
    vertex_count: i64,
    index_count: i64,
) -> Result<MeshPayload<'_>, Error> {
    let lens = expected_mesh_buffer_bytes(format, vertex_count, index_count);
    let expected = mesh_body_bytes(format, vertex_count, index_count);
    if expected != bytes.len() as u128 {
        return Err(err(
            "payload-size",
            format!(
                "a dynamic mesh body is {} bytes, its shape needs {expected}",
                bytes.len()
            ),
        ));
    }
    let mut aabb = [0f32; 6];
    for (k, a) in aabb.iter_mut().enumerate() {
        *a = le_f32(bytes, 4 * k);
    }
    let mut uv_scale = [0f32; 4];
    for (k, u) in uv_scale.iter_mut().enumerate() {
        *u = le_f32(bytes, 24 + 4 * k);
    }
    let mut p = 40usize;
    let mut take = |n: u128| {
        let s = &bytes[p..p + n as usize];
        p += n as usize;
        s
    };
    let vertex_data = take(lens[0]);
    let attribute_data = take(lens[1]);
    let skin_data = take(lens[2]);
    let index_data = take(lens[3]);
    Ok(MeshPayload {
        primitive,
        format,
        vertex_count,
        index_count,
        aabb,
        uv_scale,
        vertex_data,
        attribute_data,
        skin_data,
        index_data,
    })
}
