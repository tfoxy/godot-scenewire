//! The bounded rigid3d transaction block. Version 1 carries its quads inline; version 3
//! ([`materials`]) names meshes and textures that are fetched by hash, and may also go to a browser.
//! Version 4 ([`scene`]) does so for a whole scene, in any window.

use crate::wire::{Error, F32s};

pub mod materials;
pub mod resources;
pub mod scene;

pub(crate) const VERSION: u32 = 1;
pub(crate) const BROWSER_VERSION: u32 = 3;
pub(crate) const SCENE_VERSION: u32 = 4;
pub(crate) const SIZE: [i64; 2] = [640, 360];
const CAMERA_BYTES: usize = 61;
const MESH_BYTES: usize = 103;
const MAX_MESHES: usize = 2;
const TOLERANCE: f64 = 0.0001;
const INDICES: [u8; 6] = [0, 1, 2, 0, 2, 3];

/// What a receiver of version 3 or 4 shows for an object whose texture it does not have. An object whose
/// mesh is missing is left out in both modes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MissingResources {
    /// The object is left out.
    Omit,
    /// The object is drawn in its material's color, holes filled.
    Solid,
}

impl MissingResources {
    pub(crate) fn parse(text: &[u8]) -> Option<Self> {
        match text {
            b"omit" => Some(Self::Omit),
            b"solid" => Some(Self::Solid),
            _ => None,
        }
    }
}

/// Global transform with the basis in row-major order. Rigid, except for an object of version 4.
#[derive(Clone, Debug, PartialEq)]
pub struct Pose {
    pub basis: [[f32; 3]; 3],
    pub origin: [f32; 3],
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Color {
    Red,
    Blue,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Mesh {
    pub pose: Pose,
    pub vertices: [[f32; 3]; 4],
    pub indices: [u8; 6],
    pub color: Color,
}

/// Complete world for one accepted picture, in mesh registration order.
#[derive(Clone, Debug, PartialEq)]
pub struct World {
    pub camera: Pose,
    pub fov_degrees: f32,
    pub near: f32,
    pub far: f32,
    pub meshes: Vec<Mesh>,
}

pub(crate) fn valid_count(count: u64) -> bool {
    (0..=MAX_MESHES).any(|n| count == (CAMERA_BYTES + MESH_BYTES * n) as u64)
}

fn pose(f: F32s<'_>) -> Option<Pose> {
    rotation(f).filter(|p| p.origin.iter().all(|v| (-32.0..=32.0).contains(v)))
}

/// A finite origin and a basis that is a rotation.
fn rotation(f: F32s<'_>) -> Option<Pose> {
    let basis = [f.arr::<3>(0), f.arr::<3>(3), f.arr::<3>(6)];
    let origin = f.arr::<3>(9);
    if !basis.iter().flatten().chain(&origin).all(|v| v.is_finite()) {
        return None;
    }
    // Do the tolerance checks on the decoded binary32 entries in binary64.
    let rows = basis.map(|row| row.map(f64::from));
    let dot = |a: [f64; 3], b: [f64; 3]| a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    for (i, &row) in rows.iter().enumerate() {
        for (j, &other) in rows[..=i].iter().enumerate() {
            let expected = if i == j { 1.0 } else { 0.0 };
            if (dot(row, other) - expected).abs() > TOLERANCE {
                return None;
            }
        }
    }
    let [a, b, c] = rows;
    let cross = [
        b[1] * c[2] - b[2] * c[1],
        b[2] * c[0] - b[0] * c[2],
        b[0] * c[1] - b[1] * c[0],
    ];
    ((dot(a, cross) - 1.0).abs() <= TOLERANCE).then_some(Pose { basis, origin })
}

pub(crate) fn decode(bytes: &[u8], offset: usize) -> Result<World, Error> {
    let invalid = |detail: &str| {
        Error::new(
            "rigid3d-world",
            format!("record at offset {offset}: {detail}"),
        )
    };
    if !valid_count(bytes.len() as u64) {
        return Err(invalid("invalid rigid3d block length"));
    }
    let mesh_count = usize::from(bytes[CAMERA_BYTES - 1]);
    if mesh_count > MAX_MESHES || bytes.len() != CAMERA_BYTES + mesh_count * MESH_BYTES {
        return Err(invalid(
            "rigid3d mesh count does not match block length or exceeds 2",
        ));
    }
    let camera_data = F32s(&bytes[..CAMERA_BYTES - 1]);
    let camera = pose(camera_data).ok_or_else(|| invalid("invalid rigid3d camera pose"))?;
    let [fov_degrees, near, far] = camera_data.arr::<3>(12);
    if [fov_degrees, near, far] != [90.0, 0.1, 20.0] {
        return Err(invalid("invalid rigid3d camera projection"));
    }
    let mut meshes = Vec::with_capacity(mesh_count);
    for data in bytes[CAMERA_BYTES..].chunks_exact(MESH_BYTES) {
        let f = F32s(&data[..96]);
        let pose = pose(f).ok_or_else(|| invalid("invalid rigid3d mesh pose"))?;
        let vertices = [f.arr(12), f.arr(15), f.arr(18), f.arr(21)];
        let a = vertices[1][0];
        let b = vertices[0][1];
        if !(0.125..=4.0).contains(&a)
            || !(0.125..=4.0).contains(&b)
            || vertices != [[-a, b, 0.0], [a, b, 0.0], [a, -b, 0.0], [-a, -b, 0.0]]
        {
            return Err(invalid("invalid rigid3d quad vertices"));
        }
        if data[96..102] != INDICES {
            return Err(invalid("invalid rigid3d quad indices"));
        }
        let color = match data[102] {
            1 => Color::Red,
            2 => Color::Blue,
            _ => return Err(invalid("invalid rigid3d mesh color")),
        };
        meshes.push(Mesh {
            pose,
            vertices,
            indices: INDICES,
            color,
        });
    }
    Ok(World {
        camera,
        fov_degrees,
        near,
        far,
        meshes,
    })
}
