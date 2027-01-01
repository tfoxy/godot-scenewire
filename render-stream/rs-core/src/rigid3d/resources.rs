//! The payloads a [`World`] names, for a receiver of version 2 or 3. Each is checked against its world
//! entry and decoded once, when it arrives, and held while a world that the receiver names to
//! [`Resources::retain`] names it.

use std::collections::{HashMap, HashSet};

use super::materials::{Material, MeshRef, Object, TextureRef, World};
use super::MissingResources;
use crate::payload::Mesh3dPayload;
use crate::state::Hash;
use crate::wire::Error;

/// What a version 3 receiver draws `object` of `world` with, when `has` tells which payloads it has:
/// the object's material, or a flat one for a cutout whose texture is missing in mode `Solid`.
/// `None` leaves the object out.
pub fn drawn_material(
    world: &World,
    object: &Object,
    missing: MissingResources,
    has: impl Fn(&Hash) -> bool,
) -> Option<Material> {
    if !has(&Hash(world.meshes[usize::from(object.mesh)].hash)) {
        return None;
    }
    match object.material {
        Material::Cutout { color, texture }
            if !has(&Hash(world.textures[usize::from(texture)].hash)) =>
        {
            (missing == MissingResources::Solid).then_some(Material::Flat { color })
        }
        material => Some(material),
    }
}

/// A decoded payload.
pub enum Body {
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
    /// `None` once it was taken.
    body: Option<Body>,
}

/// The decoded payloads a receiver holds for its worlds.
#[derive(Default)]
pub struct Resources {
    held: HashMap<Hash, Held>,
}

impl Resources {
    pub fn holds(&self, hash: &Hash) -> bool {
        self.held.contains_key(hash)
    }

    /// The decoded body of `hash`. `None` when it is not held or was taken.
    pub fn body(&self, hash: &Hash) -> Option<&Body> {
        self.held.get(hash)?.body.as_ref()
    }

    /// Gives the decoded body of `hash` away, once. The hash stays held.
    pub fn take(&mut self, hash: &Hash) -> Option<Body> {
        self.held.get_mut(hash)?.body.take()
    }

    pub fn clear(&mut self) {
        self.held.clear();
    }

    /// Drops every payload whose hash is not in `named`.
    pub fn retain(&mut self, named: &HashSet<Hash>) {
        self.held.retain(|hash, _| named.contains(hash));
    }

    /// Checks `bytes` against the entry of `world` that names `hash` and decodes them, unless
    /// `hash` is already held. `Ok(false)` when `world` does not name `hash`. Bytes that a world
    /// names both as a mesh and as a texture pass neither way.
    pub fn decode(&mut self, world: &World, hash: Hash, bytes: &[u8]) -> Result<bool, Error> {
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

    /// Whether every entry of `world` is held as the world names it.
    pub fn check(&self, world: &World) -> Result<(), Error> {
        self.check_entries(world, true)
    }

    /// Whether what is held of `world` was checked against the entries it has.
    pub fn check_held(&self, world: &World) -> Result<(), Error> {
        self.check_entries(world, false)
    }

    fn check_entries(&self, world: &World, complete: bool) -> Result<(), Error> {
        let meshes = world.meshes.iter().map(|m| Entry::Mesh(*m));
        let textures = world.textures.iter().map(|t| Entry::Texture(*t));
        for (hash, entry) in world.hashes().zip(meshes.chain(textures)) {
            match self.held.get(&hash) {
                Some(held) if held.entry == entry => {}
                Some(_) => {
                    return Err(Error::new(
                        "resource-invalid",
                        format!(
                        "payload {}: the world entry differs from the one it was checked against",
                        hash.to_hex()
                    ),
                    ));
                }
                None if !complete => {}
                None => {
                    return Err(Error::new(
                        "resource-unavailable",
                        format!("payload {} is needed and was not provided", hash.to_hex()),
                    ));
                }
            }
        }
        Ok(())
    }
}
