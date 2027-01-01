//! rigid3d versions 2 and 3 (render-stream.md "Rigid3D world"): the meshes and textures
//! the world names, and the world itself, as the receiver reads them.

use render_stream_core::rigid3d::materials::{Material, Object, World};
use render_stream_core::rigid3d::resources::{Body, Resources};
use render_stream_core::state::Hash;

use crate::vt::{gd, Vt};

/// Writes the decoded arrays of `hash` and forgets them; an empty Dictionary when `hash` is not held
/// or was already read.
pub(crate) fn read(resources: &mut Resources, hash: &Hash, v: &mut Vt) {
    v.clear();
    match resources.take(hash) {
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

fn widen(values: &[f32]) -> Vec<f64> {
    values.iter().map(|&x| f64::from(x)).collect()
}

/// The `rigid3d` Dictionary of an accepted version 2 or 3 picture: the camera, and per object its
/// pose, mesh hash, material kind (1 flat, 2 cutout), color and texture hash ("" for flat).
/// `material` tells what each object is drawn with; `None` leaves it out.
pub(crate) fn write_picture(
    v: &mut Vt,
    world: &World,
    material: impl Fn(&Object) -> Option<Material>,
) {
    let objects: Vec<(&Object, Material)> = world
        .objects
        .iter()
        .filter_map(|o| Some((o, material(o)?)))
        .collect();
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
    v.array(objects.len());
    // The decoder has checked every index against its table.
    for (object, material) in objects {
        let (kind, color, texture) = match material {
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
