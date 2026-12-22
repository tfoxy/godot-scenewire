// Mesh, multimesh and particle resources and their wire values.
#ifndef GRC_RS2_SNAPSHOT_MESH_H
#define GRC_RS2_SNAPSHOT_MESH_H

#include "rs2_snapshot_wire.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace grc {
namespace rs2 {

inline constexpr const char *kMeshPayloadSchema = "render-stream-mesh/1";

// render-stream.md "Mesh payload": the custom AABB occupies six floats in mesh_f32 per present
// (non-freed) mesh entry.
inline constexpr std::size_t kMeshAabbFloats = 6;

// render-stream.md "Mesh payload": the five RenderingServer 2D primitive types a surface may
// declare.
enum class Primitive : std::uint8_t { Points, Lines, LineStrip, Triangles, TriangleStrip };
inline const char *to_wire(Primitive v) {
  switch (v) {
  case Primitive::Points: return "points";
  case Primitive::Lines: return "lines";
  case Primitive::LineStrip: return "line_strip";
  case Primitive::Triangles: return "triangles";
  case Primitive::TriangleStrip: return "triangle_strip";
  }
  return "triangles";
}

enum class MeshStatus : std::uint8_t { Ok, Unsupported, Freed };
inline const char *to_wire(MeshStatus v) {
  switch (v) {
  case MeshStatus::Ok: return "ok";
  case MeshStatus::Unsupported: return "unsupported";
  case MeshStatus::Freed: return "freed";
  }
  return "ok";
}

enum class MeshReason : std::uint8_t { MeshFormat, MeshBlendShapes, PayloadTooLarge };
inline const char *to_wire(MeshReason v) {
  switch (v) {
  case MeshReason::MeshFormat: return "mesh-format";
  case MeshReason::MeshBlendShapes: return "mesh-blend-shapes";
  case MeshReason::PayloadTooLarge: return "payload-too-large";
  }
  return "mesh-format";
}

// render-stream.md "Session record": the capture's dynamic-mesh classification policy
// (GRC_MESH_DYNAMIC, GRC_MESH_DYNAMIC_FRAMES, GRC_MESH_DYNAMIC_MAX_BYTES), encoded as
// resources.mesh_dynamic {"mode","frames","max_bytes"} at /11 only.
enum class MeshDynamicMode : std::uint8_t { Auto, Off, All };

inline const char *to_wire(MeshDynamicMode v) {
  switch (v) {
  case MeshDynamicMode::Off: return "off";
  case MeshDynamicMode::All: return "all";
  case MeshDynamicMode::Auto: break;
  }
  return "auto";
}

struct MeshDynamicPolicy {
  MeshDynamicMode mode = MeshDynamicMode::Auto;
  std::int32_t frames = 4;          // 1..60: P3-LV's K
  std::uint64_t max_bytes = 65536;  // a mesh whose bodies total more stays static; 0 = none qualify
};

// One surface of an "ok" mesh entry: the render-stream-mesh/1 payload's hash and whole-payload
// byte length, plus the shape fields a receiver needs before fetching that payload.
struct MeshSurface {
  std::string hash;  // 64 lowercase hex, the sha256 of the whole GRM1 payload
  std::uint64_t payload_bytes = 0;
  Primitive primitive = Primitive::Triangles;
  // The engine's raw ARRAY_FORMAT_* bitmask; format version bit 35 means
  // this can exceed 32 bits, so it is a signed 64-bit value, never interpreted by this codec.
  std::int64_t format = 0;
  std::int32_t vertex_count = 0;
  std::int32_t index_count = 0;
  // --- new at /11 (render-stream.md "Meshes"): a dynamic mesh's surface body, the GRM1
  // payload without its 12-byte header and its meta (40 geometry bytes, then the vertex,
  // attribute, skin and index bytes). Set exactly on the surfaces of a `dynamic` mesh, whose
  // `hash` is then not encoded (null on the wire) and whose `payload_bytes` is the body's length.
  // Shared, never copied by a snapshot (P3-CAP).
  std::shared_ptr<const std::vector<std::uint8_t>> body;
  // HC3, capture-side only, never encoded: true when `hash` is not the
  // payload's SHA-256 but a capture-local key: it tells one content from another and names no
  // payload in any map, store or served set (the surface's bytes are `body`). Only a
  // dynamic surface of a /11 snapshot that nothing below /11 reads has one; no /11 transaction
  // encodes a dynamic surface's hash, and make_patch compares such a surface by its mesh's content
  // serial (rs2_diff.cpp mesh_surface_equal).
  bool hash_is_key = false;
};

// One mesh-table entry (render-stream.md "Meshes"). `has_aabb` is false exactly for
// `status == Freed` ("f": null); `custom_aabb` is six floats (position xyz, size xyz), all zero
// meaning "no custom AABB set".
struct MeshEntry {
  std::uint32_t id = 0;
  Origin origin = Origin::Created;                         // new at /8: Created or Adopted
  AdoptedContent adopted_content = AdoptedContent::None;  // new at /8
  MeshStatus status = MeshStatus::Ok;
  bool has_reason = false;
  MeshReason reason = MeshReason::MeshFormat;
  std::uint64_t version = 1;
  bool has_aabb = true;
  std::array<float, 6> custom_aabb = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  std::vector<MeshSurface> surfaces;
  // --- new at /11 (render-stream.md "Meshes"). Only an `ok` mesh is dynamic.
  // A dynamic mesh's surfaces carry `body`, not a hash: it encodes `hash: null` per surface and
  // its bodies travel in the transaction's `mesh_u8` block (the entry key `u8`). Ignored below /11.
  bool dynamic = false;
  // The mirror's content serial of a dynamic mesh ("Capture policy", "Change detection"): it moves
  // exactly when the surface bytes change, so equal serials mean equal bodies. make_patch() sends a
  // dynamic mesh's bodies (u8 non-null) when the target's serial differs from the base's.
  std::uint64_t content_serial = 0;
};

enum class MultimeshStatus : std::uint8_t { Ok, Unsupported, Freed };
// Rule 2's reasons, in the order the mirror decides them (the first that applies).
enum class MultimeshReason : std::uint8_t {
  Multimesh3d,
  MultimeshIndirect,
  MultimeshInterpolated,
  UnknownMesh,
  PayloadTooLarge,
};
enum class MultimeshFormat : std::uint8_t { TwoD, ThreeD };

inline const char *to_wire(MultimeshStatus v) {
  switch (v) {
  case MultimeshStatus::Ok: return "ok";
  case MultimeshStatus::Unsupported: return "unsupported";
  case MultimeshStatus::Freed: return "freed";
  }
  return "ok";
}
inline const char *to_wire(MultimeshReason v) {
  switch (v) {
  case MultimeshReason::Multimesh3d: return "multimesh-3d";
  case MultimeshReason::MultimeshIndirect: return "multimesh-indirect";
  case MultimeshReason::MultimeshInterpolated: return "multimesh-interpolated";
  case MultimeshReason::UnknownMesh: return "unknown-mesh";
  case MultimeshReason::PayloadTooLarge: return "payload-too-large";
  }
  return "multimesh-3d";
}
inline const char *to_wire(MultimeshFormat v) { return v == MultimeshFormat::TwoD ? "2d" : "3d"; }

// Rule 4: floats per instance in a 2d multimesh's buffer.
inline std::uint32_t multimesh_stride(bool colors, bool custom) {
  return 8u + (colors ? 4u : 0u) + (custom ? 4u : 0u);
}

// One multimesh-table entry (rule 2). `custom_aabb` is six floats (position xyz, size xyz), all
// zero meaning none set; it is not encoded for a `freed` entry (`aabb_f` null). `buffer` is the
// host's TRANSFORM_2D buffer (per instance [xx, yx, 0, ox, xy, yy, 0, oy], then colour RGBA, then
// custom RGBA), `instances * multimesh_stride()` floats, set exactly on an `ok` entry; shared and
// immutable, so a snapshot copies a pointer (P3-CAP). `buffer_serial` moves exactly when the
// mirror's shadow buffer's bytes change (rule 2), so make_patch() writes the floats (`buffer_f`
// non-null) when the target's serial differs from the base's (rule 3). Neither is on the wire.
struct MultimeshEntry {
  std::uint32_t id = 0;
  Origin origin = Origin::Created;  // Created or Adopted
  MultimeshStatus status = MultimeshStatus::Ok;
  bool has_reason = false;
  MultimeshReason reason = MultimeshReason::Multimesh3d;
  std::uint64_t version = 1;
  bool has_mesh = false;  // false -> "mesh": null
  std::uint32_t mesh = 0;
  MultimeshFormat format = MultimeshFormat::TwoD;
  bool colors = false;
  bool custom = false;
  std::int32_t instances = 0;
  std::int32_t visible = -1;
  std::array<float, 6> custom_aabb = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  std::shared_ptr<const std::vector<float>> buffer;
  std::uint64_t buffer_serial = 0;
};

// --- new at /12 (PM5): the particles table (render-stream.md "Particles") ------------

enum class ParticlesStatus : std::uint8_t { Ok, Unsupported, Freed };
// The reasons in priority order (the first that applies).
enum class ParticlesReason : std::uint8_t {
  Particles3d, UnknownMaterial, UnknownMesh, UnknownParticles,
};
inline const char *to_wire(ParticlesStatus v) {
  switch (v) {
  case ParticlesStatus::Ok: return "ok";
  case ParticlesStatus::Unsupported: return "unsupported";
  case ParticlesStatus::Freed: return "freed";
  }
  return "ok";
}
inline const char *to_wire(ParticlesReason v) {
  switch (v) {
  case ParticlesReason::Particles3d: return "particles-3d";
  case ParticlesReason::UnknownMaterial: return "unknown-material";
  case ParticlesReason::UnknownMesh: return "unknown-mesh";
  case ParticlesReason::UnknownParticles: return "unknown-particles";
  }
  return "particles-3d";
}
inline const char *particles_draw_order_wire(std::int32_t v) {
  static const char *const kNames[] = {"index", "lifetime", "reverse_lifetime", "view_depth"};
  return v >= 0 && v < 4 ? kNames[v] : "index";
}
inline const char *particles_transform_align_wire(std::int32_t v) {
  static const char *const kNames[] = {"disabled", "z_billboard", "y_to_velocity",
                                       "z_billboard_y_to_velocity"};
  return v >= 0 && v < 4 ? kNames[v] : "disabled";
}

inline constexpr std::size_t kParticlesBaseFloats = 31;  // + 12 per trail bind pose
inline constexpr std::size_t kParticleEmitFloats = 23;
inline constexpr std::size_t kParticleEmitTail = 4096;    // the emit log's bounded tail

// One particles-table entry. `floats` holds the 31 + 12 x trail_poses floats in wire order
// (shared, immutable); it is null exactly for a `freed` entry. `draw_passes` holds each pass's
// mesh wire id, 0 for null.
struct ParticlesEntry {
  std::uint32_t id = 0;
  Origin origin = Origin::Created;  // PM7: Adopted for an emitter that existed before arm
  ParticlesStatus status = ParticlesStatus::Ok;
  bool has_reason = false;
  ParticlesReason reason = ParticlesReason::Particles3d;
  std::uint64_t version = 1;
  bool mode_2d = false;  // false: "3d" (GLES3's default)
  bool emitting = false;
  std::int32_t amount = 0;
  bool one_shot = false;
  std::int32_t fixed_fps = 0;
  bool interpolate = true;
  bool fractional_delta = false;
  bool local = false;
  std::int32_t draw_order = 0;
  std::int32_t transform_align = 0;
  bool trails = false;
  std::uint32_t trail_poses = 0;
  std::uint32_t seed = 0;
  std::uint64_t restarts = 0;
  std::uint64_t emits = 0;
  std::uint64_t process_requests = 0;
  std::uint32_t process_material = 0;  // 0: null
  std::vector<std::uint32_t> draw_passes;
  std::uint32_t subemitter = 0;        // 0: null
  std::shared_ptr<const std::vector<float>> floats;
};

// One accepted particles_emit (render-stream.md "Particles").
struct ParticleEmit {
  std::uint32_t particles = 0;
  std::uint64_t restarts = 0;
  std::uint32_t flags = 0;
  std::array<float, kParticleEmitFloats> floats{};
};

// One host frame's emits (call order), the unit of the capture's append-only emit log.
struct EmitChunk {
  std::uint64_t frame = 0;
  std::vector<ParticleEmit> emits;
};
// The log's bounded tail: the chunks still held, oldest first (at most kParticleEmitTail emits).
// Shared and immutable; a snapshot copies a pointer.
using EmitTail = std::vector<std::shared_ptr<const EmitChunk>>;

}  // namespace rs2
}  // namespace grc

#endif  // GRC_RS2_SNAPSHOT_MESH_H
