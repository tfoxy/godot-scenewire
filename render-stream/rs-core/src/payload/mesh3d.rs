//! render-stream-mesh3d/1 (GRG1, render-stream.md "3D mesh payload"): one indexed triangle list
//! with a position and a UV per vertex.

use super::{err, GRG1_MAGIC};
use crate::wire::{le_f32, le_u32, Error};

const HEADER_BYTES: usize = 16;
const POSITION_BYTES: usize = 12;
const UV_BYTES: usize = 8;
const INDEX_BYTES: usize = 4;
const MIN_VERTICES: usize = 3;
const MAX_VERTICES: usize = 1024;
const MIN_INDICES: usize = 3;
const MAX_INDICES: usize = 3072;
const MAX_COORDINATE: f32 = 4.0;

/// Triangles are clockwise from the front, as in Godot, and every index names a vertex.
#[derive(Clone, Debug, PartialEq)]
pub struct Mesh3dPayload {
    pub positions: Vec<[f32; 3]>,
    pub uvs: Vec<[f32; 2]>,
    pub indices: Vec<u32>,
}

/// Consecutive vectors of `N` f32, unchecked.
pub(super) fn vectors<const N: usize>(data: &[u8]) -> Vec<[f32; N]> {
    data.chunks_exact(4 * N)
        .map(|v| std::array::from_fn(|i| le_f32(v, 4 * i)))
        .collect()
}

pub fn decode_mesh3d(bytes: &[u8]) -> Result<Mesh3dPayload, Error> {
    if bytes.get(..8) != Some(&GRG1_MAGIC[..]) {
        return Err(err(
            "payload-magic",
            "the first 8 bytes are not the GRG1 magic",
        ));
    }
    if bytes.len() < HEADER_BYTES {
        return Err(err("payload-length", "the GRG1 header is cut short"));
    }
    let vertex_count = le_u32(bytes, 8) as usize;
    let index_count = le_u32(bytes, 12) as usize;
    if !(MIN_VERTICES..=MAX_VERTICES).contains(&vertex_count) {
        return Err(err(
            "payload-size",
            format!("vertex count {vertex_count} is outside 3..1024"),
        ));
    }
    if !(MIN_INDICES..=MAX_INDICES).contains(&index_count) || index_count % 3 != 0 {
        return Err(err(
            "payload-size",
            format!("index count {index_count} is not a multiple of 3 in 3..3072"),
        ));
    }
    let uvs_at = HEADER_BYTES + vertex_count * POSITION_BYTES;
    let indices_at = uvs_at + vertex_count * UV_BYTES;
    let length = indices_at + index_count * INDEX_BYTES;
    if bytes.len() != length {
        return Err(err(
            "payload-length",
            format!(
                "payload is {} bytes, {vertex_count} vertices and {index_count} indices take {length}",
                bytes.len()
            ),
        ));
    }
    let positions = vectors::<3>(&bytes[HEADER_BYTES..uvs_at]);
    // A range test also refuses NaN and the infinities.
    let inside = |v: &f32| (-MAX_COORDINATE..=MAX_COORDINATE).contains(v);
    if let Some(at) = positions.iter().position(|p| !p.iter().all(inside)) {
        return Err(err(
            "payload-value",
            format!("position of vertex {at} is not finite within -4..4"),
        ));
    }
    let uvs = vectors::<2>(&bytes[uvs_at..indices_at]);
    if let Some(at) = uvs
        .iter()
        .position(|uv| !uv.iter().all(|v| (0.0..=1.0).contains(v)))
    {
        return Err(err(
            "payload-value",
            format!("UV of vertex {at} is not finite within 0..1"),
        ));
    }
    let indices: Vec<u32> = bytes[indices_at..]
        .chunks_exact(INDEX_BYTES)
        .map(|i| le_u32(i, 0))
        .collect();
    if let Some((at, index)) = indices
        .iter()
        .enumerate()
        .find(|(_, &i)| i as usize >= vertex_count)
    {
        return Err(err(
            "payload-index",
            format!("index {at} is {index}, not below the vertex count {vertex_count}"),
        ));
    }
    Ok(Mesh3dPayload {
        positions,
        uvs,
        indices,
    })
}
