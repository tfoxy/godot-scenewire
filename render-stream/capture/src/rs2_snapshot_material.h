// Shader and material resources, parameter values and their wire spellings.
#ifndef GRC_RS2_SNAPSHOT_MATERIAL_H
#define GRC_RS2_SNAPSHOT_MATERIAL_H

#include "rs2_snapshot_storage.h"
#include "rs2_snapshot_wire.h"

#include <cstdint>
#include <string>
#include <vector>

namespace grc {
namespace rs2 {

inline constexpr const char *kShaderPayloadSchema = "render-stream-shader/1";

// The Variant type names a material or instance parameter may carry on the
// wire, plus the numeric packed array types. "As built" (G55w): wire spellings are this codec's
// own decision (snake_case, matching the engine's own type names) -- the design doc lists the
// scalar names and the packed-array component words without committing to one concrete array
// spelling.
enum class VariantType : std::uint8_t {
  Nil, Bool, Int, Float, Vector2, Vector2i, Rect2, Rect2i, Vector3, Vector3i,
  Transform2D, Vector4, Vector4i, Plane, Quaternion, Aabb, Basis, Transform3D,
  Projection, Color, Rid,
  PackedInt32Array, PackedInt64Array, PackedFloat32Array, PackedFloat64Array,
  PackedVector2Array, PackedVector3Array, PackedVector4Array, PackedColorArray,
};

inline const char *to_wire(VariantType v) {
  switch (v) {
  case VariantType::Nil: return "nil";
  case VariantType::Bool: return "bool";
  case VariantType::Int: return "int";
  case VariantType::Float: return "float";
  case VariantType::Vector2: return "vector2";
  case VariantType::Vector2i: return "vector2i";
  case VariantType::Rect2: return "rect2";
  case VariantType::Rect2i: return "rect2i";
  case VariantType::Vector3: return "vector3";
  case VariantType::Vector3i: return "vector3i";
  case VariantType::Transform2D: return "transform2d";
  case VariantType::Vector4: return "vector4";
  case VariantType::Vector4i: return "vector4i";
  case VariantType::Plane: return "plane";
  case VariantType::Quaternion: return "quaternion";
  case VariantType::Aabb: return "aabb";
  case VariantType::Basis: return "basis";
  case VariantType::Transform3D: return "transform3d";
  case VariantType::Projection: return "projection";
  case VariantType::Color: return "color";
  case VariantType::Rid: return "rid";
  case VariantType::PackedInt32Array: return "packed_int32_array";
  case VariantType::PackedInt64Array: return "packed_int64_array";
  case VariantType::PackedFloat32Array: return "packed_float32_array";
  case VariantType::PackedFloat64Array: return "packed_float64_array";
  case VariantType::PackedVector2Array: return "packed_vector2_array";
  case VariantType::PackedVector3Array: return "packed_vector3_array";
  case VariantType::PackedVector4Array: return "packed_vector4_array";
  case VariantType::PackedColorArray: return "packed_color_array";
  }
  return "nil";
}

// The number of float64 components `param_f64` holds per element of this
// type (0 for nil/rid, which never contribute floats), in Godot's own member order.
inline int variant_components(VariantType v) {
  switch (v) {
  case VariantType::Nil: return 0;
  case VariantType::Bool: return 1;
  case VariantType::Int: return 1;
  case VariantType::Float: return 1;
  case VariantType::Vector2: return 2;
  case VariantType::Vector2i: return 2;
  case VariantType::Rect2: return 4;
  case VariantType::Rect2i: return 4;
  case VariantType::Vector3: return 3;
  case VariantType::Vector3i: return 3;
  case VariantType::Transform2D: return 6;
  case VariantType::Vector4: return 4;
  case VariantType::Vector4i: return 4;
  case VariantType::Plane: return 4;
  case VariantType::Quaternion: return 4;
  case VariantType::Aabb: return 6;
  case VariantType::Basis: return 9;
  case VariantType::Transform3D: return 12;
  case VariantType::Projection: return 16;
  case VariantType::Color: return 4;
  case VariantType::Rid: return 0;
  case VariantType::PackedInt32Array: return 1;
  case VariantType::PackedInt64Array: return 1;
  case VariantType::PackedFloat32Array: return 1;
  case VariantType::PackedFloat64Array: return 1;
  case VariantType::PackedVector2Array: return 2;
  case VariantType::PackedVector3Array: return 3;
  case VariantType::PackedVector4Array: return 4;
  case VariantType::PackedColorArray: return 4;
  }
  return 0;
}

// --- new at /5: a material or instance-shader-parameter value (render-stream.md "Shaders and materials") -----------------------------------------------------------------
//
// `floats` holds `n * variant_components(type)` values in Godot's own member order
// (transform2d as /0's xforms; basis row-major; projection by column); it is empty for `nil` and
// `rid`. `has_tex` is true exactly for `type == Rid`, naming an entry in the texture table. `n` is
// 1 for every non-array type and the element count for a packed array.
struct Param {
  std::string name;
  VariantType type = VariantType::Nil;
  std::int32_t n = 1;
  bool has_tex = false;
  std::uint32_t tex = 0;
  std::vector<double> floats;
};

// The name order of parameters, in which the stream lists global names: that of their UTF-16 code
// units, which is how the receivers compare names.
inline bool param_name_less(const std::string &a, const std::string &b) {
  // UTF-8 bytes order as code points do, and UTF-16 units differ from that in one place only: a
  // supplementary code point (a lead byte from 0xf0) is a surrogate pair, which sorts below
  // U+E000..U+FFFF (lead bytes 0xee and 0xef).
  const std::size_t n = a.size() < b.size() ? a.size() : b.size();
  std::size_t i = 0;
  while (i < n && a[i] == b[i]) ++i;
  if (i == n) return a.size() < b.size();
  const auto x = static_cast<unsigned char>(a[i]);
  const auto y = static_cast<unsigned char>(b[i]);
  if (x >= 0xf0 && (y == 0xee || y == 0xef)) return true;
  if (y >= 0xf0 && (x == 0xee || x == 0xef)) return false;
  return x < y;
}

// render-stream.md "Shaders and materials".
enum class ShaderMode : std::uint8_t { CanvasItem, Spatial, Particles, Sky, Fog };
inline const char *to_wire(ShaderMode v) {
  switch (v) {
  case ShaderMode::CanvasItem: return "canvas_item";
  case ShaderMode::Spatial: return "spatial";
  case ShaderMode::Particles: return "particles";
  case ShaderMode::Sky: return "sky";
  case ShaderMode::Fog: return "fog";
  }
  return "canvas_item";
}

enum class ShaderStatus : std::uint8_t { Ok, Unsupported };
inline const char *to_wire(ShaderStatus v) {
  return v == ShaderStatus::Ok ? "ok" : "unsupported";
}

enum class ShaderReason : std::uint8_t {
  ShaderMode, ShaderScreenTexture, ShaderSdf, ShaderTime, ShaderGlobalUniform,
  ShaderExcluded, PayloadTooLarge, PayloadUnavailable,
  // new at /8: an adopted shader whose
  // code the capture could not recover (its preprocessing failed on an #include).
  ShaderAdoptInclude,
};
inline const char *to_wire(ShaderReason v) {
  switch (v) {
  case ShaderReason::ShaderMode: return "shader-mode";
  case ShaderReason::ShaderScreenTexture: return "shader-screen-texture";
  case ShaderReason::ShaderSdf: return "shader-sdf";
  case ShaderReason::ShaderTime: return "shader-time";
  case ShaderReason::ShaderGlobalUniform: return "shader-global-uniform";
  case ShaderReason::ShaderExcluded: return "shader-excluded";
  case ShaderReason::PayloadTooLarge: return "payload-too-large";
  case ShaderReason::PayloadUnavailable: return "payload-unavailable";
  case ShaderReason::ShaderAdoptInclude: return "shader-adopt-include";
  }
  return "shader-mode";
}

// Listed in `uses`, for information only (never drives `reason` except
// in the priority order D11 states: time, screen-texture, sdf, global-uniform, mode).
enum class ShaderUse : std::uint8_t {
  GlobalUniform, InstanceUniform, Light, ScreenTexture, Sdf, Time,
};
inline const char *to_wire(ShaderUse v) {
  switch (v) {
  case ShaderUse::GlobalUniform: return "global_uniform";
  case ShaderUse::InstanceUniform: return "instance_uniform";
  case ShaderUse::Light: return "light";
  case ShaderUse::ScreenTexture: return "screen_texture";
  case ShaderUse::Sdf: return "sdf";
  case ShaderUse::Time: return "time";
  }
  return "time";
}

// D4: whether a shader's code travels as a GRP1 payload, is withheld by policy, or (shader has no
// code yet) is null on the wire -- represented here by ShaderEntry::has_source.
enum class ShaderSource : std::uint8_t { Payload, Withheld };
inline const char *to_wire(ShaderSource v) {
  return v == ShaderSource::Payload ? "payload" : "withheld";
}

// The CanvasItemMaterial-generated shader's recognized blend/light modes.
enum class BlendMode : std::uint8_t { Mix, Add, Sub, Mul, PremulAlpha, Disabled };
inline const char *to_wire(BlendMode v) {
  switch (v) {
  case BlendMode::Mix: return "mix";
  case BlendMode::Add: return "add";
  case BlendMode::Sub: return "sub";
  case BlendMode::Mul: return "mul";
  case BlendMode::PremulAlpha: return "premul_alpha";
  case BlendMode::Disabled: return "disabled";
  }
  return "mix";
}

enum class LightMode : std::uint8_t { Normal, Unshaded, LightOnly };
inline const char *to_wire(LightMode v) {
  switch (v) {
  case LightMode::Normal: return "normal";
  case LightMode::Unshaded: return "unshaded";
  case LightMode::LightOnly: return "light_only";
  }
  return "normal";
}

enum class MaterialStatus : std::uint8_t { Ok, Unsupported };
inline const char *to_wire(MaterialStatus v) {
  return v == MaterialStatus::Ok ? "ok" : "unsupported";
}

enum class MaterialReason : std::uint8_t { UnknownShader, UnknownTexture, ParamType, ParamRange };
inline const char *to_wire(MaterialReason v) {
  switch (v) {
  case MaterialReason::UnknownShader: return "unknown-shader";
  case MaterialReason::UnknownTexture: return "unknown-texture";
  case MaterialReason::ParamType: return "param-type";
  case MaterialReason::ParamRange: return "param-range";
  }
  return "unknown-shader";
}

// The session's declared shader-source policy.
enum class ShaderPolicy : std::uint8_t { Source, Params, Exclude, ParametersOnly };
inline const char *to_wire(ShaderPolicy v) {
  switch (v) {
  case ShaderPolicy::Source: return "source";
  // The stricter local choice still uses the /24 params wire spelling.
  case ShaderPolicy::ParametersOnly:
  case ShaderPolicy::Params: return "params";
  case ShaderPolicy::Exclude: return "exclude";
  }
  return "source";
}

// A CanvasItemMaterial-recognized engine-generated shader, described rather
// than carried as a GRP1 payload-identified blob of unrecognized text.
struct BuiltinCanvasItemMaterial {
  BlendMode blend_mode = BlendMode::Mix;
  LightMode light_mode = LightMode::Normal;
  bool particles_animation = false;
};

// --- new at /12 (PM5, render-stream.md "Particles") ----------
// ParticleProcessMaterial::MaterialKey (scene/resources/particle_process_material.h _compute_key)
// spelled out. The enums follow the engine's (EmissionShape, ParticleFlags, Parameter,
// SubEmitterMode, CollisionMode); `particle_flags` and `textures` are bit masks in enum order.
inline constexpr int kPpmParamCount = 18;      // ParticleProcessMaterial::PARAM_MAX
inline constexpr int kPpmFlagCount = 4;        // PARTICLE_FLAG_MAX
inline constexpr int kPpmEmissionShapes = 7;   // EMISSION_SHAPE_MAX
inline constexpr int kPpmSubEmitterModes = 5;  // SUB_EMITTER_MAX
inline constexpr int kPpmCollisionModes = 3;   // COLLISION_MAX
struct BuiltinParticleProcessMaterial {
  std::uint8_t emission_shape = 0;   // EMISSION_SHAPE_*
  std::uint32_t particle_flags = 0;  // bit i: PARTICLE_FLAG_i
  std::uint32_t textures = 0;        // bit i: Parameter i has a texture (texture_mask)
  bool color_ramp = false;           // texture_color
  bool color_initial_ramp = false;   // has_initial_ramp
  bool alpha_curve = false;
  bool emission_curve = false;
  bool velocity_limit_curve = false;      // limiter_curve
  bool orbit_velocity_curve_xyz = false;  // orbit_uses_curve_xyz
  bool emission_color_texture = false;    // has_emission_color
  std::uint8_t sub_emitter = 0;           // SUB_EMITTER_*
  bool attractor = false;                 // attractor_enabled
  std::uint8_t collision = 0;             // COLLISION_*
  bool collision_scale = false;
  bool turbulence = false;                // turbulence_enabled

  bool operator==(const BuiltinParticleProcessMaterial &o) const {
    return emission_shape == o.emission_shape && particle_flags == o.particle_flags &&
           textures == o.textures && color_ramp == o.color_ramp &&
           color_initial_ramp == o.color_initial_ramp && alpha_curve == o.alpha_curve &&
           emission_curve == o.emission_curve && velocity_limit_curve == o.velocity_limit_curve &&
           orbit_velocity_curve_xyz == o.orbit_velocity_curve_xyz &&
           emission_color_texture == o.emission_color_texture && sub_emitter == o.sub_emitter &&
           attractor == o.attractor && collision == o.collision &&
           collision_scale == o.collision_scale && turbulence == o.turbulence;
  }
  bool operator!=(const BuiltinParticleProcessMaterial &o) const { return !(*this == o); }
};

inline const char *ppm_emission_shape_wire(std::uint8_t v) {
  static const char *const kNames[] = {"point",  "sphere",          "sphere_surface", "box",
                                       "points", "directed_points", "ring"};
  return v < kPpmEmissionShapes ? kNames[v] : "point";
}
inline const char *ppm_flag_wire(int i) {
  static const char *const kNames[] = {"align_y_to_velocity", "rotate_y", "disable_z",
                                       "damping_as_friction"};
  return i >= 0 && i < kPpmFlagCount ? kNames[i] : "";
}
inline const char *ppm_param_wire(int i) {
  static const char *const kNames[] = {
      "initial_linear_velocity", "angular_velocity",       "orbit_velocity",
      "linear_accel",            "radial_accel",           "tangential_accel",
      "damping",                 "angle",                  "scale",
      "hue_variation",           "anim_speed",             "anim_offset",
      "turb_influence_over_life", "turb_vel_influence",    "turb_init_displacement",
      "radial_velocity",         "directional_velocity",   "scale_over_velocity"};
  return i >= 0 && i < kPpmParamCount ? kNames[i] : "";
}
inline const char *ppm_sub_emitter_wire(std::uint8_t v) {
  static const char *const kNames[] = {"disabled", "constant", "at_end", "at_collision",
                                       "at_start"};
  return v < kPpmSubEmitterModes ? kNames[v] : "disabled";
}
inline const char *ppm_collision_wire(std::uint8_t v) {
  static const char *const kNames[] = {"disabled", "rigid", "hide_on_contact"};
  return v < kPpmCollisionModes ? kNames[v] : "disabled";
}

// `shader_set_default_texture_parameter` entries, sorted by (name, index).
struct DefaultTextureRef {
  std::string name;
  std::int32_t index = 0;
  std::uint32_t tex = 0;
};

// One shader-table entry (render-stream.md "Shaders and materials"). `mode`/`source`/`hash` are null
// (has_mode/has_source/has_hash false) exactly for a shader with no code yet (`shader_create`
// before any `shader_set_code`); `payload_bytes` is 0 in that case too.
struct ShaderEntry {
  std::uint32_t id = 0;
  Origin origin = Origin::Created;  // new at /8: Created or Adopted
  ShaderStatus status = ShaderStatus::Ok;
  bool has_reason = false;
  ShaderReason reason = ShaderReason::ShaderMode;
  std::uint64_t version = 1;
  bool has_mode = false;
  ShaderMode mode = ShaderMode::CanvasItem;
  bool has_source = false;
  ShaderSource source = ShaderSource::Payload;
  bool has_hash = false;  // false -> "hash": null
  std::string hash;       // 64 lowercase hex, the sha256 of the whole GRP1 payload
  std::uint64_t payload_bytes = 0;
  bool has_builtin = false;  // false -> "builtin": null
  BuiltinCanvasItemMaterial builtin;
  // PM5 (/12): the `particle_process_material` builtin (has_builtin stays false for it). Encoded
  // at /12 only; the entry is then `ok`.
  bool has_ppm = false;
  BuiltinParticleProcessMaterial ppm;
  std::vector<ShaderUse> uses;                      // sorted ascending by wire spelling (As built)
  std::vector<DefaultTextureRef> default_textures;  // sorted by (name, index)
};

// One material-table entry. `shader` is null (has_shader false) exactly when the material has no
// shader bound (a fresh `material_create()`, or after `material_set_shader(RID())`).
struct MaterialEntry {
  std::uint32_t id = 0;
  Origin origin = Origin::Created;  // new at /8: Created or Adopted
  MaterialStatus status = MaterialStatus::Ok;
  bool has_reason = false;
  MaterialReason reason = MaterialReason::UnknownShader;
  std::uint64_t version = 1;
  bool has_shader = false;
  std::uint32_t shader = 0;
  SharedVector<Param> params;  // sorted by name (byte order); shared, P3-CAP
};

}  // namespace rs2
}  // namespace grc

#endif  // GRC_RS2_SNAPSHOT_MATERIAL_H
