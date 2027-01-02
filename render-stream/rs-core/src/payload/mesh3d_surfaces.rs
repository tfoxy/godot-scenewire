//! render-stream-mesh3d/2 (GRG2, render-stream.md "3D mesh payload, version 2"): a triangle list
//! with a position and a UV per vertex for each of a mesh's surfaces.

use super::mesh3d::vectors;
use super::{err, GRG2_MAGIC};
use crate::rigid3d::scene::MAX_SURFACES;
use crate::wire::{le_u32, Error};

const HEADER_BYTES: usize = 12;
const SIZES_BYTES: usize = 8;
const POSITION_BYTES: usize = 12;
const VERTEX_BYTES: usize = 20;
const INDEX_BYTES: usize = 4;

/// Triangles are clockwise from the front, as in Godot, and every index names a vertex of this
/// surface.
#[derive(Clone, Debug, PartialEq)]
pub struct Mesh3dSurface {
    pub positions: Vec<[f32; 3]>,
    pub uvs: Vec<[f32; 2]>,
    pub indices: Vec<u32>,
}

/// One to sixteen surfaces, in order. The length of `bytes` bounds everything allocated here.
pub fn decode_mesh3d_surfaces(bytes: &[u8]) -> Result<Vec<Mesh3dSurface>, Error> {
    if bytes.get(..8) != Some(&GRG2_MAGIC[..]) {
        return Err(err(
            "payload-magic",
            "the first 8 bytes are not the GRG2 magic",
        ));
    }
    if bytes.len() < HEADER_BYTES {
        return Err(err("payload-length", "the GRG2 header is cut short"));
    }
    let count = le_u32(bytes, 8) as usize;
    if !(1..=MAX_SURFACES).contains(&count) {
        return Err(err(
            "payload-size",
            format!("surface count {count} is outside 1..{MAX_SURFACES}"),
        ));
    }
    let data_at = HEADER_BYTES + count * SIZES_BYTES;
    if bytes.len() < data_at {
        return Err(err("payload-length", "the GRG2 sizes are cut short"));
    }
    let sizes: Vec<(u32, u32)> = bytes[HEADER_BYTES..data_at]
        .chunks_exact(SIZES_BYTES)
        .map(|s| (le_u32(s, 0), le_u32(s, 4)))
        .collect();
    if let Some(at) = sizes
        .iter()
        .position(|&(v, i)| v < 3 || i < 3 || i % 3 != 0)
    {
        return Err(err(
            "payload-size",
            format!("surface {at} has under 3 vertices, or no whole number of triangles"),
        ));
    }
    // In u64, sixteen pairs of u32 cannot overflow; on wasm32 a usize could.
    let length = data_at as u64
        + sizes
            .iter()
            .map(|&(v, i)| VERTEX_BYTES as u64 * u64::from(v) + INDEX_BYTES as u64 * u64::from(i))
            .sum::<u64>();
    if bytes.len() as u64 != length {
        return Err(err(
            "payload-length",
            format!("payload is {} bytes, its sizes take {length}", bytes.len()),
        ));
    }

    let mut rest = &bytes[data_at..];
    let mut take = |len: usize| {
        let (part, tail) = rest.split_at(len);
        rest = tail;
        part
    };
    let mut surfaces = Vec::with_capacity(count);
    for (at, (vertices, indices)) in sizes.into_iter().enumerate() {
        let positions = vectors::<3>(take(vertices as usize * POSITION_BYTES));
        let uvs = vectors::<2>(take(vertices as usize * (VERTEX_BYTES - POSITION_BYTES)));
        let indices: Vec<u32> = take(indices as usize * INDEX_BYTES)
            .chunks_exact(INDEX_BYTES)
            .map(|i| le_u32(i, 0))
            .collect();
        if !positions
            .iter()
            .flatten()
            .chain(uvs.iter().flatten())
            .all(|v| v.is_finite())
        {
            return Err(err(
                "payload-value",
                format!("surface {at} has a position or UV that is not finite"),
            ));
        }
        if let Some(index) = indices.iter().find(|&&i| i >= vertices) {
            return Err(err(
                "payload-index",
                format!("surface {at}: index {index} is not below its vertex count {vertices}"),
            ));
        }
        surfaces.push(Mesh3dSurface {
            positions,
            uvs,
            indices,
        });
    }
    Ok(surfaces)
}
