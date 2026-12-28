//! rigid3d version 2 (render-stream.md "Version 2" under "Rigid3D world"): the meshes and textures
//! the world names. Each is checked against its world entry and decoded once, when its payload
//! arrives, and held while the newest accepted world or the drawn one names it.

use std::collections::{HashMap, HashSet};

use render_stream_core::payload::Mesh3dPayload;
use render_stream_core::rigid3d::materials::{Material, MeshRef, TextureRef, World};
use render_stream_core::state::Hash;
use render_stream_core::wire::Error;

use crate::vt::{gd, Vt};

/// A decoded payload, until the receiver reads it.
enum Body {
    Mesh(Mesh3dPayload),
    Texture {
        width: u16,
        height: u16,
        rgba8: Vec<u8>,
    },
}

/// The world entry a payload was checked against.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Entry {
    Mesh(MeshRef),
    Texture(TextureRef),
}

struct Held {
    entry: Entry,
    /// `None` once the receiver has read it.
    body: Option<Body>,
}

#[derive(Default)]
pub(crate) struct Resources {
    held: HashMap<Hash, Held>,
}

impl Resources {
    pub(crate) fn holds(&self, hash: &Hash) -> bool {
        self.held.contains_key(hash)
    }

    pub(crate) fn clear(&mut self) {
        self.held.clear();
    }

    /// Drops every payload whose hash is not in `named`.
    pub(crate) fn retain(&mut self, named: &HashSet<Hash>) {
        self.held.retain(|hash, _| named.contains(hash));
    }

    /// Checks `bytes` against the entry of `world` that names `hash` and decodes them, unless
    /// `hash` is already held. `Ok(false)` when `world` does not name `hash`. Bytes that a world
    /// names both as a mesh and as a texture pass neither way.
    pub(crate) fn decode(
        &mut self,
        world: &World,
        hash: Hash,
        bytes: &[u8],
    ) -> Result<bool, Error> {
        let mesh = world.meshes.iter().find(|m| m.hash == hash.0);
        let texture = world.textures.iter().find(|t| t.hash == hash.0);
        if mesh.is_none() && texture.is_none() {
            return Ok(false);
        }
        if self.holds(&hash) {
            return Ok(true);
        }
        let mut held = None;
        if let Some(mesh) = mesh {
            held = Some(Held {
                entry: Entry::Mesh(*mesh),
                body: Some(Body::Mesh(mesh.decode_body(bytes)?)),
            });
        }
        if let Some(entry) = texture {
            let decoded = entry.decode_body(bytes)?;
            held = Some(Held {
                entry: Entry::Texture(*entry),
                body: Some(Body::Texture {
                    width: entry.width,
                    height: entry.height,
                    rgba8: decoded.data.to_vec(),
                }),
            });
        }
        self.held.extend(held.map(|held| (hash, held)));
        Ok(true)
    }

    /// Whether every entry of `world` is held as the world names it. Err is "<code>: <detail>".
    pub(crate) fn check(&self, world: &World) -> Result<(), String> {
        let meshes = world.meshes.iter().map(|m| Entry::Mesh(*m));
        let textures = world.textures.iter().map(|t| Entry::Texture(*t));
        for (hash, entry) in world.hashes().zip(meshes.chain(textures)) {
            match self.held.get(&hash) {
                Some(held) if held.entry == entry => {}
                Some(_) => {
                    return Err(format!(
                        "resource-invalid: payload {}: the world entry differs from the one it was checked against",
                        hash.to_hex()
                    ));
                }
                None => {
                    return Err(format!(
                        "resource-unavailable: payload {} is needed and was not provided",
                        hash.to_hex()
                    ));
                }
            }
        }
        Ok(())
    }

    /// Writes the decoded arrays of `hash` and forgets them; an empty Dictionary when `hash` is
    /// not held or was already read.
    pub(crate) fn read(&mut self, hash: &Hash, v: &mut Vt) {
        v.clear();
        match self.held.get_mut(hash).and_then(|held| held.body.take()) {
            Some(Body::Mesh(mesh)) => {
                v.dict(3);
                v.key("positions");
                let positions: Vec<f64> = widen(mesh.positions.as_flattened());
                v.packed_f(gd::PACKED_VECTOR3_ARRAY, mesh.positions.len(), &positions);
                v.key("uvs");
                let uvs: Vec<f64> = widen(mesh.uvs.as_flattened());
                v.packed_f(gd::PACKED_VECTOR2_ARRAY, mesh.uvs.len(), &uvs);
                v.key("indices");
                let indices: Vec<i64> = mesh.indices.iter().map(|&i| i64::from(i)).collect();
                v.packed_i(gd::PACKED_INT32_ARRAY, &indices);
            }
            Some(Body::Texture {
                width,
                height,
                rgba8,
            }) => {
                v.dict(3);
                v.key("width");
                v.int(i64::from(width));
                v.key("height");
                v.int(i64::from(height));
                v.key("rgba8");
                v.bytes(&rgba8);
            }
            None => v.dict(0),
        }
    }
}

fn widen(values: &[f32]) -> Vec<f64> {
    values.iter().map(|&x| f64::from(x)).collect()
}

/// The `rigid3d` Dictionary of an accepted version 2 picture: the camera, and per object its pose,
/// mesh hash, material kind (1 flat, 2 cutout), color and texture hash ("" for flat).
pub(crate) fn write_picture(v: &mut Vt, world: &World) {
    v.dict(5);
    v.key("camera");
    crate::core::write_pose(v, &world.camera);
    v.key("fov");
    v.float(f64::from(world.fov_degrees));
    v.key("near");
    v.float(f64::from(world.near));
    v.key("far");
    v.float(f64::from(world.far));
    v.key("objects");
    v.array(world.objects.len());
    // The decoder has checked every index against its table.
    for object in &world.objects {
        let (kind, color, texture) = match object.material {
            Material::Flat { color } => (1, color, None),
            Material::Cutout { color, texture } => {
                (2, color, Some(&world.textures[usize::from(texture)]))
            }
        };
        v.dict(5);
        v.key("pose");
        crate::core::write_pose(v, &object.pose);
        v.key("mesh");
        v.str(&Hash(world.meshes[usize::from(object.mesh)].hash).to_hex());
        v.key("material");
        v.int(kind);
        v.key("color");
        let [r, g, b] = color.map(f64::from);
        v.math_f(gd::COLOR, &[r, g, b, 1.0]);
        v.key("texture");
        v.str(&texture.map(|t| Hash(t.hash).to_hex()).unwrap_or_default());
    }
}
