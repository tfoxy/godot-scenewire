//! The rigid3d version 4 world block (render-stream.md "Version 4"): many objects with lasting
//! numbers, their meshes, textures and materials in tables, and a moving camera.

use super::materials::{check_body, u16_at, u32_at, TextureRef};
use super::{rotation, Pose};
use crate::payload::{self, Mesh3dSurface};
use crate::state::Hash;
use crate::wire::{Error, F32s};

/// `resources.payloads` of a session that grants version 4, in order.
pub(crate) const PAYLOADS: [&str; 4] = [
    "render-stream-mesh/1",
    "render-stream-mesh3d/2",
    "render-stream-shader/1",
    "render-stream-texture/1",
];

const CAMERA_BYTES: usize = 60;
const COUNTS_BYTES: usize = 8;
const MESH_BYTES: usize = 37;
const TEXTURE_BYTES: usize = 40;
const MATERIAL_BYTES: usize = 42;
/// Without the material indices, two bytes for each surface of the object's mesh.
const OBJECT_BYTES: usize = 54;
const MAX_MESHES: usize = 1024;
const MAX_TEXTURES: usize = 512;
const MAX_MATERIALS: usize = 1024;
const MAX_OBJECTS: usize = 1024;
/// Also the limit of the mesh payload, GRG2.
pub(crate) const MAX_SURFACES: usize = 16;
const MAX_SIDE: u16 = 4096;
const NO_TEXTURE: u16 = u16::MAX;

const MIN_BYTES: usize = CAMERA_BYTES + COUNTS_BYTES;
const MAX_BYTES: usize = MIN_BYTES
    + MAX_MESHES * MESH_BYTES
    + MAX_TEXTURES * TEXTURE_BYTES
    + MAX_MATERIALS * MATERIAL_BYTES
    + MAX_OBJECTS * (OBJECT_BYTES + 2 * MAX_SURFACES);

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MeshRef {
    pub hash: [u8; 32],
    pub len: u32,
    /// 1 to 16, and the number of materials of every object that uses the mesh.
    pub surfaces: u8,
}

impl MeshRef {
    /// Checks a fetched body against this entry and decodes it.
    pub fn decode_body(&self, body: &[u8]) -> Result<Vec<Mesh3dSurface>, Error> {
        check_body(body, &self.hash, self.len)?;
        let surfaces = payload::decode_mesh3d_surfaces(body)?;
        if surfaces.len() != usize::from(self.surfaces) {
            return Err(Error::new(
                "payload-shape",
                format!(
                    "payload has {} surfaces, the world entry names {}",
                    surfaces.len(),
                    self.surfaces
                ),
            ));
        }
        Ok(surfaces)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Sampling {
    Nearest,
    Linear,
    NearestMipmaps,
    LinearMipmaps,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Transparency {
    None,
    /// A fragment whose opacity is below the limit is dropped.
    Cutout(f32),
}

/// Unlit. The product of texture and color is taken in linear light.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Material {
    /// Encoded sRGB and opacity, each in [0, 1].
    pub color: [f32; 4],
    pub uv_offset: [f32; 2],
    pub uv_scale: [f32; 2],
    /// Index into [`World::textures`].
    pub texture: Option<u16>,
    pub two_sided: bool,
    pub repeat: bool,
    pub sampling: Sampling,
    pub transparency: Transparency,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Object {
    /// Stands for one object of the host for the whole session. Not 0.
    pub number: u32,
    /// Any finite basis: scaled, mirrored, sheared or singular.
    pub pose: Pose,
    /// Index into [`World::meshes`].
    pub mesh: u16,
    /// Where the object's indices start in [`World::surface_materials`].
    first_material: u32,
}

/// The complete world of one accepted picture. Every entry of a table is used, and `objects`
/// ascends by number.
#[derive(Clone, Debug, PartialEq)]
pub struct World {
    pub camera: Pose,
    pub fov_degrees: f32,
    pub near: f32,
    pub far: f32,
    pub meshes: Vec<MeshRef>,
    pub textures: Vec<TextureRef>,
    pub materials: Vec<Material>,
    pub objects: Vec<Object>,
    /// Every object's material indices in one list, see [`World::object_materials`].
    surface_materials: Vec<u16>,
}

impl World {
    /// The index into [`World::materials`] of each surface of `object`, in surface order.
    pub fn object_materials(&self, object: &Object) -> &[u16] {
        let first = object.first_material as usize;
        let surfaces = usize::from(self.meshes[usize::from(object.mesh)].surfaces);
        &self.surface_materials[first..first + surfaces]
    }

    /// Every payload this world names: meshes, then textures.
    pub fn hashes(&self) -> impl Iterator<Item = Hash> + '_ {
        let meshes = self.meshes.iter().map(|m| Hash(m.hash));
        meshes.chain(self.textures.iter().map(|t| Hash(t.hash)))
    }

    pub(crate) fn payload_lengths(&self) -> impl Iterator<Item = u32> + '_ {
        let meshes = self.meshes.iter().map(|m| m.len);
        meshes.chain(self.textures.iter().map(|t| t.len))
    }
}

/// Only the range: the exact length depends on the counts inside the block.
pub(crate) fn valid_count(count: u64) -> bool {
    (MIN_BYTES as u64..=MAX_BYTES as u64).contains(&count)
}

fn material(data: &[u8]) -> Result<Material, &'static str> {
    let f = F32s(&data[..36]);
    let (color, uv, cutoff) = (f.arr::<4>(0), f.arr::<4>(4), f.arr::<1>(8)[0]);
    let unit = |v: &f32| (0.0..=1.0).contains(v);
    if !color.iter().all(unit) {
        return Err("material color is outside 0..1");
    }
    if !uv.iter().all(|v| v.is_finite()) {
        return Err("material texture offset or scale is not finite");
    }
    if !unit(&cutoff) {
        return Err("material cutout limit is outside 0..1");
    }
    let flag = |v: u8| match v {
        0 => Ok(false),
        1 => Ok(true),
        _ => Err("invalid material sides or repeat"),
    };
    let texture = u16_at(data, 36);
    Ok(Material {
        color,
        uv_offset: [uv[0], uv[1]],
        uv_scale: [uv[2], uv[3]],
        texture: (texture != NO_TEXTURE).then_some(texture),
        two_sided: flag(data[38])?,
        repeat: flag(data[39])?,
        sampling: match data[40] {
            0 => Sampling::Nearest,
            1 => Sampling::Linear,
            2 => Sampling::NearestMipmaps,
            3 => Sampling::LinearMipmaps,
            _ => return Err("invalid material sampling"),
        },
        transparency: match data[41] {
            0 => Transparency::None,
            1 => Transparency::Cutout(cutoff),
            2 => return Err("smooth transparency is not supported yet"),
            _ => return Err("invalid material transparency"),
        },
    })
}

/// Marks an entry as used. False when `index` is outside the table.
fn mark(used: &mut [bool], index: u16) -> bool {
    used.get_mut(usize::from(index))
        .map(|u| *u = true)
        .is_some()
}

fn has_duplicate(hashes: impl Iterator<Item = [u8; 32]>) -> bool {
    let mut seen = std::collections::HashSet::new();
    hashes.into_iter().any(|hash| !seen.insert(hash))
}

pub(crate) fn decode(bytes: &[u8], offset: usize) -> Result<World, Error> {
    parse(bytes).map_err(|detail| {
        Error::new(
            "rigid3d-world",
            format!("record at offset {offset}: {detail}"),
        )
    })
}

fn parse(bytes: &[u8]) -> Result<World, &'static str> {
    if !valid_count(bytes.len() as u64) {
        return Err("invalid block length");
    }
    let (head, mut rest) = bytes.split_at(MIN_BYTES);
    let camera_data = F32s(&head[..CAMERA_BYTES]);
    let camera = rotation(camera_data).ok_or("camera pose is not a finite rotation and origin")?;
    let [fov_degrees, near, far] = camera_data.arr::<3>(12);
    // Comparisons with NaN are false, so it is refused.
    if !(fov_degrees > 0.0 && fov_degrees < 180.0 && near > 0.0 && far > near && far.is_finite()) {
        return Err("invalid camera projection");
    }

    let count = |at: usize| usize::from(u16_at(head, CAMERA_BYTES + 2 * at));
    let (mesh_count, texture_count) = (count(0), count(1));
    let (material_count, object_count) = (count(2), count(3));
    if mesh_count > MAX_MESHES
        || texture_count > MAX_TEXTURES
        || material_count > MAX_MATERIALS
        || object_count > MAX_OBJECTS
    {
        return Err("a table count is above its limit");
    }
    let mut take = |len: usize| {
        let (part, tail) = rest
            .split_at_checked(len)
            .ok_or("the tables exceed the block length")?;
        rest = tail;
        Ok::<_, &'static str>(part)
    };

    let meshes: Vec<MeshRef> = take(mesh_count * MESH_BYTES)?
        .chunks_exact(MESH_BYTES)
        .map(|data| MeshRef {
            hash: data[..32].try_into().unwrap(),
            len: u32_at(data, 32),
            surfaces: data[36],
        })
        .collect();
    if !meshes
        .iter()
        .all(|m| (1..=MAX_SURFACES).contains(&usize::from(m.surfaces)))
    {
        return Err("mesh surface count is outside 1..16");
    }
    if has_duplicate(meshes.iter().map(|m| m.hash)) {
        return Err("duplicate mesh entry");
    }
    let textures: Vec<TextureRef> = take(texture_count * TEXTURE_BYTES)?
        .chunks_exact(TEXTURE_BYTES)
        .map(|data| TextureRef {
            hash: data[..32].try_into().unwrap(),
            len: u32_at(data, 32),
            width: u16_at(data, 36),
            height: u16_at(data, 38),
        })
        .collect();
    let side = 1..=MAX_SIDE;
    if !textures
        .iter()
        .all(|t| side.contains(&t.width) && side.contains(&t.height))
    {
        return Err("texture side is outside 1..4096");
    }
    if has_duplicate(textures.iter().map(|t| t.hash)) {
        return Err("duplicate texture entry");
    }
    let materials = take(material_count * MATERIAL_BYTES)?
        .chunks_exact(MATERIAL_BYTES)
        .map(material)
        .collect::<Result<Vec<_>, _>>()?;
    let mut textures_used = vec![false; textures.len()];
    if !materials
        .iter()
        .filter_map(|m| m.texture)
        .all(|t| mark(&mut textures_used, t))
    {
        return Err("texture index is out of range");
    }

    let mut meshes_used = vec![false; meshes.len()];
    let mut materials_used = vec![false; materials.len()];
    let mut objects: Vec<Object> = Vec::with_capacity(object_count);
    let mut surface_materials = Vec::with_capacity(object_count);
    for _ in 0..object_count {
        let data = take(OBJECT_BYTES)?;
        let number = u32_at(data, 0);
        if number <= objects.last().map_or(0, |o| o.number) {
            return Err("object numbers do not ascend from 1");
        }
        let f = F32s(&data[4..52]);
        let pose = Pose {
            basis: [f.arr(0), f.arr(3), f.arr(6)],
            origin: f.arr(9),
        };
        if !f.arr::<12>(0).iter().all(|v| v.is_finite()) {
            return Err("object pose is not finite");
        }
        let mesh = u16_at(data, 52);
        if !mark(&mut meshes_used, mesh) {
            return Err("mesh index is out of range");
        }
        let first_material = surface_materials.len() as u32;
        let surfaces = usize::from(meshes[usize::from(mesh)].surfaces);
        for index in take(2 * surfaces)?.chunks_exact(2) {
            let index = u16_at(index, 0);
            if !mark(&mut materials_used, index) {
                return Err("material index is out of range");
            }
            surface_materials.push(index);
        }
        objects.push(Object {
            number,
            pose,
            mesh,
            first_material,
        });
    }
    if !rest.is_empty() {
        return Err("the tables do not fill the block");
    }
    if [meshes_used, textures_used, materials_used]
        .iter()
        .flatten()
        .any(|used| !used)
    {
        return Err("unused table entry");
    }
    Ok(World {
        camera,
        fov_degrees,
        near,
        far,
        meshes,
        textures,
        materials,
        objects,
        surface_materials,
    })
}
