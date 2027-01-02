//! The rigid3d version 3 world block. It names each mesh and texture by the SHA-256 and length of
//! its payload, and the objects refer to those two tables by index.

use super::{pose, Pose};
use crate::payload::{self, Mesh3dPayload, TexturePayload};
use crate::state::Hash;
use crate::wire::{self, Error, F32s};

/// `resources.payloads` of a session that grants version 3, in order.
pub(crate) const PAYLOADS: [&str; 4] = [
    "render-stream-mesh/1",
    "render-stream-mesh3d/1",
    "render-stream-shader/1",
    "render-stream-texture/1",
];

const CAMERA_BYTES: usize = 60;
const MESH_BYTES: usize = 36;
const TEXTURE_BYTES: usize = 40;
const OBJECT_BYTES: usize = 63;
const MAX_MESHES: usize = 2;
const MAX_TEXTURES: usize = 2;
const MAX_OBJECTS: usize = 4;
const MAX_SIDE: u16 = 256;
const NO_TEXTURE: u8 = 255;

/// SHA-256 of a payload, and that payload's length.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MeshRef {
    pub hash: [u8; 32],
    pub len: u32,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TextureRef {
    pub hash: [u8; 32],
    pub len: u32,
    pub width: u16,
    pub height: u16,
}

/// Unlit, opaque in depth, back faces culled. Components are encoded sRGB values in [0, 1].
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Material {
    Flat {
        color: [f32; 3],
    },
    /// Texture color times `color`; a texel is dropped when its alpha is below 0.5.
    Cutout {
        color: [f32; 3],
        texture: u8,
    },
}

#[derive(Clone, Debug, PartialEq)]
pub struct Object {
    pub pose: Pose,
    /// Index into [`World::meshes`].
    pub mesh: u8,
    pub material: Material,
}

/// Complete world for one accepted picture. Both tables are in order of first use by the objects,
/// without duplicates or unused entries.
#[derive(Clone, Debug, PartialEq)]
pub struct World {
    pub camera: Pose,
    pub fov_degrees: f32,
    pub near: f32,
    pub far: f32,
    pub meshes: Vec<MeshRef>,
    pub textures: Vec<TextureRef>,
    pub objects: Vec<Object>,
}

/// A fetched body is the named payload only with the entry's length and SHA-256.
pub(super) fn check_body(body: &[u8], hash: &[u8; 32], len: u32) -> Result<(), Error> {
    if body.len() as u64 != u64::from(len) {
        return Err(Error::new(
            "payload-length",
            format!(
                "payload is {} bytes, the world entry names {len}",
                body.len()
            ),
        ));
    }
    let actual = wire::sha256(body);
    if actual.0 != *hash {
        return Err(Error::new(
            "resource-hash",
            format!(
                "payload sha256 {} disagrees with the named hash {}",
                actual.to_hex(),
                Hash(*hash).to_hex()
            ),
        ));
    }
    Ok(())
}

impl MeshRef {
    /// Checks a fetched body against this entry and decodes it.
    pub fn decode_body(&self, body: &[u8]) -> Result<Mesh3dPayload, Error> {
        check_body(body, &self.hash, self.len)?;
        payload::decode_mesh3d(body)
    }
}

impl TextureRef {
    /// Checks a fetched body against this entry and decodes it: an RGBA8 GRT1 payload of the
    /// named size without mipmaps.
    pub fn decode_body<'a>(&self, body: &'a [u8]) -> Result<TexturePayload<'a>, Error> {
        check_body(body, &self.hash, self.len)?;
        let texture = payload::decode_texture(body)?;
        let size = [i64::from(self.width), i64::from(self.height)];
        if texture.format != "RGBA8" || texture.mipmaps || [texture.width, texture.height] != size {
            return Err(Error::new(
                "payload-shape",
                format!(
                    "payload is {} {}x{} mipmaps={}, the world entry names RGBA8 {}x{} without mipmaps",
                    texture.format,
                    texture.width,
                    texture.height,
                    texture.mipmaps,
                    self.width,
                    self.height
                ),
            ));
        }
        Ok(texture)
    }
}

/// The entries of a [`World`] whose payload the receiver does not hold.
#[derive(Debug, Default, PartialEq, Eq)]
pub struct Needed {
    pub meshes: Vec<MeshRef>,
    pub textures: Vec<TextureRef>,
}

impl World {
    /// Every payload this world names: meshes, then textures. The validator adds these to the
    /// picture's names; a receiver adds them to the hashes its drawn picture holds.
    pub fn hashes(&self) -> impl Iterator<Item = Hash> + '_ {
        let meshes = self.meshes.iter().map(|m| Hash(m.hash));
        meshes.chain(self.textures.iter().map(|t| Hash(t.hash)))
    }

    /// What a receiver fetches before it can draw this world.
    pub fn needed(&self, held: impl Fn(&Hash) -> bool) -> Needed {
        let meshes = self.meshes.iter().filter(|m| !held(&Hash(m.hash)));
        let textures = self.textures.iter().filter(|t| !held(&Hash(t.hash)));
        Needed {
            meshes: meshes.copied().collect(),
            textures: textures.copied().collect(),
        }
    }

    pub(crate) fn payload_lengths(&self) -> impl Iterator<Item = u32> + '_ {
        let meshes = self.meshes.iter().map(|m| m.len);
        meshes.chain(self.textures.iter().map(|t| t.len))
    }
}

fn block_len(meshes: usize, textures: usize, objects: usize) -> usize {
    CAMERA_BYTES + 3 + meshes * MESH_BYTES + textures * TEXTURE_BYTES + objects * OBJECT_BYTES
}

/// Whether some legal set of table counts has this length. The largest is 467.
pub(crate) fn valid_count(count: u64) -> bool {
    (0..=MAX_MESHES).any(|m| {
        (0..=MAX_TEXTURES).any(|t| (0..=MAX_OBJECTS).any(|o| count == block_len(m, t, o) as u64))
    })
}

/// One `u8` count, at most `max`, followed by that many entries of `size` bytes.
fn table<'a>(rest: &mut &'a [u8], max: usize, size: usize) -> Option<Vec<&'a [u8]>> {
    let (&count, tail) = rest.split_first()?;
    let count = usize::from(count);
    if count > max || tail.len() < count * size {
        return None;
    }
    let (entries, tail) = tail.split_at(count * size);
    *rest = tail;
    Some(entries.chunks_exact(size).collect())
}

pub(super) fn u32_at(data: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(data[at..at + 4].try_into().unwrap())
}

pub(super) fn u16_at(data: &[u8], at: usize) -> u16 {
    u16::from_le_bytes(data[at..at + 2].try_into().unwrap())
}

/// Advance the first-use count of a table: an index is one already used or the next one.
fn first_use(used: &mut u8, index: u8) -> bool {
    if index > *used {
        return false;
    }
    if index == *used {
        *used += 1;
    }
    true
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
    let camera_data = F32s(&bytes[..CAMERA_BYTES]);
    let camera = pose(camera_data).ok_or_else(|| invalid("invalid rigid3d camera pose"))?;
    let [fov_degrees, near, far] = camera_data.arr::<3>(12);
    if [fov_degrees, near, far] != [90.0, 0.1, 20.0] {
        return Err(invalid("invalid rigid3d camera projection"));
    }

    let mut rest = &bytes[CAMERA_BYTES..];
    let mesh_table = table(&mut rest, MAX_MESHES, MESH_BYTES)
        .ok_or_else(|| invalid("invalid rigid3d mesh table"))?;
    let texture_table = table(&mut rest, MAX_TEXTURES, TEXTURE_BYTES)
        .ok_or_else(|| invalid("invalid rigid3d texture table"))?;
    let object_table = table(&mut rest, MAX_OBJECTS, OBJECT_BYTES)
        .ok_or_else(|| invalid("invalid rigid3d object table"))?;
    if !rest.is_empty() {
        return Err(invalid(
            "rigid3d table counts do not match the block length",
        ));
    }

    let mut meshes: Vec<MeshRef> = Vec::with_capacity(mesh_table.len());
    for data in mesh_table {
        let hash: [u8; 32] = data[..32].try_into().unwrap();
        if meshes.iter().any(|m| m.hash == hash) {
            return Err(invalid("duplicate rigid3d mesh entry"));
        }
        meshes.push(MeshRef {
            hash,
            len: u32_at(data, 32),
        });
    }
    let mut textures: Vec<TextureRef> = Vec::with_capacity(texture_table.len());
    for data in texture_table {
        let hash: [u8; 32] = data[..32].try_into().unwrap();
        if textures.iter().any(|t| t.hash == hash) {
            return Err(invalid("duplicate rigid3d texture entry"));
        }
        let (width, height) = (u16_at(data, 36), u16_at(data, 38));
        if !(1..=MAX_SIDE).contains(&width) || !(1..=MAX_SIDE).contains(&height) {
            return Err(invalid("rigid3d texture side is outside 1..256"));
        }
        textures.push(TextureRef {
            hash,
            len: u32_at(data, 32),
            width,
            height,
        });
    }

    let mut objects = Vec::with_capacity(object_table.len());
    let (mut meshes_used, mut textures_used) = (0, 0);
    for data in object_table {
        let pose = pose(F32s(&data[..48])).ok_or_else(|| invalid("invalid rigid3d object pose"))?;
        let mesh = data[48];
        if usize::from(mesh) >= meshes.len() || !first_use(&mut meshes_used, mesh) {
            return Err(invalid("rigid3d mesh index is out of range or order"));
        }
        let color = F32s(&data[50..62]).arr::<3>(0);
        if !color.iter().all(|c| (0.0..=1.0).contains(c)) {
            return Err(invalid("rigid3d color is outside 0..1"));
        }
        let texture = data[62];
        let material = match data[49] {
            1 if texture == NO_TEXTURE => Material::Flat { color },
            1 => return Err(invalid("flat rigid3d material names a texture")),
            2 => {
                if usize::from(texture) >= textures.len() || !first_use(&mut textures_used, texture)
                {
                    return Err(invalid("rigid3d texture index is out of range or order"));
                }
                Material::Cutout { color, texture }
            }
            _ => return Err(invalid("invalid rigid3d material kind")),
        };
        objects.push(Object {
            pose,
            mesh,
            material,
        });
    }
    if usize::from(meshes_used) != meshes.len() || usize::from(textures_used) != textures.len() {
        return Err(invalid("unused rigid3d table entry"));
    }
    Ok(World {
        camera,
        fov_degrees,
        near,
        far,
        meshes,
        textures,
        objects,
    })
}
