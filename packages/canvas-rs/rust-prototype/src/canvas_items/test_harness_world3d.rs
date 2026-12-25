//! `canvas-items-test` with `world3d`: the world pass's harness exports. A pose is its twelve
//! values, the basis rows and then the origin.
use super::{CanvasItemsTestHarness, js};
use crate::canvas_items::world3d::{Camera, Object, Pose, World};
use wasm_bindgen::prelude::*;

fn pose(v: &[f32]) -> Pose {
    Pose {
        basis: std::array::from_fn(|r| [v[r * 3], v[r * 3 + 1], v[r * 3 + 2]]),
        origin: [v[9], v[10], v[11]],
    }
}

#[wasm_bindgen]
impl CanvasItemsTestHarness {
    pub fn create_world_mesh(
        &mut self,
        positions: &[f32],
        uvs: &[f32],
        indices: &[u32],
    ) -> Result<u32, JsValue> {
        let made = self.executor.create_world_mesh(positions, uvs, indices);
        made.map_err(js)
    }

    pub fn create_world_texture(
        &mut self,
        width: u32,
        height: u32,
        rgba: &[u8],
    ) -> Result<u32, JsValue> {
        let made = self.executor.create_world_texture(width, height, rgba);
        made.map_err(js)
    }

    /// A handle names one object, so the other kind's call ignores it.
    pub fn free_world(&mut self, handle: u32) {
        self.executor.free_world_mesh(handle);
        self.executor.free_world_texture(handle);
    }

    /// One frame of the held list over a world; returns `ExecStats` as JSON. `camera` is its
    /// pose, FOV, near and far. Each object has its pose and colour in `values` (15) and its
    /// mesh, texture (0 for none) and cutout in `ids` (3).
    pub fn execute_world(
        &mut self,
        camera: &[f32],
        values: &[f32],
        ids: &[u32],
    ) -> Result<String, JsValue> {
        let objects = values.chunks_exact(15).zip(ids.chunks_exact(3));
        let world = World {
            camera: Camera {
                pose: pose(camera),
                fov_degrees: camera[12],
                near: camera[13],
                far: camera[14],
            },
            objects: objects
                .map(|(v, id)| Object {
                    pose: pose(v),
                    mesh: id[0],
                    color: [v[12], v[13], v[14]],
                    texture: (id[1] != 0).then_some(id[1]),
                    cutout: id[2] != 0,
                })
                .collect(),
        };
        let stats = self
            .executor
            .execute_frame_world(&self.list, &[], &[], &world)
            .map_err(js)?;
        self.list.consumed();
        Ok(stats.to_json())
    }
}
