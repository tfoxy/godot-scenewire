//! Resolved meshes, surfaces, and multimesh instances.

use super::*;

wire_enum!(Primitive {
    Points = "points",
    Lines = "lines",
    LineStrip = "line_strip",
    Triangles = "triangles",
    TriangleStrip = "triangle_strip",
});

// a multimesh's transform format.
wire_enum!(MultimeshFormat { D2 = "2d", D3 = "3d" });

#[derive(Clone, PartialEq, Debug)]
pub struct MeshSurface {
    /// The surface's payload hash; `None` on a /11 dynamic surface (render-stream.md "Meshes"), whose bytes travel in the transaction's `mesh_u8` block.
    pub hash: Option<Hash>,
    /// /11 dynamic surfaces only: the SHA-256 of the surface's current body (the validator keeps
    /// the digest, not the bytes). `None` on a static surface and below /11. PH2: under
    /// `DigestPolicy::Never` a cheaper 256-bit identity of the body instead (state identity only).
    pub body_sha256: Option<Hash>,
    pub payload_bytes: i64,
    pub primitive: Primitive,
    /// The engine's raw `ARRAY_FORMAT_*` mask (may exceed 32 bits).
    pub format: i64,
    pub vertex_count: i64,
    pub index_count: i64,
}

#[derive(Clone, PartialEq, Debug)]
pub struct Mesh {
    pub id: Id,
    pub origin: Origin,
    /// /8 only: non-null exactly when `origin` is `adopted`.
    pub adopted_content: Option<AdoptedContent>,
    pub status: EntryStatus,
    /// The wire's mesh reason spelling.
    pub reason: Option<&'static str>,
    pub version: i64,
    pub custom_aabb: [f32; 6],
    pub surfaces: Vec<MeshSurface>,
}

impl Mesh {
    /// PH2: `*self = src.clone()`, reusing the surface list (see [`Material::assign_from`]).
    pub fn assign_from(&mut self, src: &Mesh) {
        self.id = src.id;
        self.origin = src.origin;
        self.adopted_content = src.adopted_content.clone();
        self.status = src.status;
        self.reason = src.reason;
        self.version = src.version;
        self.custom_aabb = src.custom_aabb;
        self.surfaces.clone_from(&src.surfaces);
    }

    /// /11: an `ok` mesh whose surfaces carry no payload hash (render-stream.md "Meshes"). The validator guarantees all of its surfaces are dynamic, and that it has one.
    pub fn is_dynamic(&self) -> bool {
        self.status == EntryStatus::Ok && self.surfaces.first().is_some_and(|s| s.hash.is_none())
    }
}

/// /11: one resolved multimesh entry. The
/// validator keeps the digest of the buffer, not its floats ([`crate::validate::Validator::multimesh_buffers`]
/// locates the floats of the transaction just accepted).
#[derive(Clone, PartialEq, Debug)]
pub struct Multimesh {
    pub id: Id,
    /// `Created` or `Adopted`.
    pub origin: Origin,
    pub status: EntryStatus,
    /// The wire's multimesh reason spelling (`None` exactly when not `unsupported`).
    pub reason: Option<&'static str>,
    pub version: i64,
    pub mesh: Option<Id>,
    pub format: MultimeshFormat,
    pub colors: bool,
    pub custom: bool,
    pub instances: i64,
    /// `multimesh_set_visible_instances`: -1 (all) or 0..`instances`.
    pub visible: i64,
    /// The six custom-AABB floats (position, size; all zero when none is set). `None` on `freed`.
    pub custom_aabb: Option<[f32; 6]>,
    /// SHA-256 of the current buffer's little-endian f32 bytes; `None` unless `ok`. PH2: under
    /// `DigestPolicy::Never` a cheaper 256-bit identity of them instead.
    pub buffer_sha256: Option<Hash>,
}

impl Multimesh {
    /// Floats per instance: 8 (`TRANSFORM_2D`) + 4 with colours + 4 with custom data.
    pub fn stride(&self) -> u64 {
        multimesh_stride(self.colors, self.custom)
    }
    /// The number of instances a draw shows: `visible`, or `instances` when it is -1.
    pub fn drawn_instances(&self) -> i64 {
        if self.visible < 0 {
            self.instances
        } else {
            self.visible.min(self.instances)
        }
    }
}

/// stride = 8 + 4·colors + 4·custom.
pub fn multimesh_stride(colors: bool, custom: bool) -> u64 {
    8 + 4 * colors as u64 + 4 * custom as u64
}
