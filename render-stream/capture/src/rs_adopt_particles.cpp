#include "rs_platform.h"
#include "rs_adopt.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_set>

#include "abi.h"
#include "hooks.h"
#include "iface.h"
#include "rs_evict.h"
#include "rs_item_meta.h"
#include "rs_mirror.h"
#include "rs_registry.h"
#include "rs_canvas_texture_resolver.h"
#include "rs_texture_release.h"
#include "rs_rid_map.h"
#include "rs_shader_payload.h"
#include "rs_texture_payload.h"
#include "rs_variant.h"

#include "rs_adopt_internal.h"

namespace grc {
namespace rs {

namespace {
// FOG-U: a declared default as its Variant (null when the declaration has no default or an
// unsupported kind). A Float is widened to float64, an Int to int64, a Bool to bool, a Vector to
// Vector2/3/4 of floats -- the types `material_set_param` carries.
std::unique_ptr<VariantSlot> uniform_default_variant(const UniformDecl &decl) {
  if (!decl.has_default || decl.kind == UniformDecl::Kind::None || decl.components < 1) {
    return nullptr;
  }
  auto v = std::make_unique<VariantSlot>();
  switch (decl.kind) {
    case UniformDecl::Kind::Float: {
      double value = static_cast<double>(decl.default_[0]);
      g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_FLOAT)(v->data, &value);
      return v;
    }
    case UniformDecl::Kind::Int: {
      std::int64_t value = static_cast<std::int64_t>(decl.default_[0]);
      g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_INT)(v->data, &value);
      return v;
    }
    case UniformDecl::Kind::Bool: {
      GDExtensionBool b = decl.default_[0] != 0.0f ? 1 : 0;
      g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_BOOL)(v->data, &b);
      return v;
    }
    case UniformDecl::Kind::Vector: {
      const GDExtensionVariantType t =
          decl.components == 2   ? GDEXTENSION_VARIANT_TYPE_VECTOR2
          : decl.components == 3 ? GDEXTENSION_VARIANT_TYPE_VECTOR3
                                 : GDEXTENSION_VARIANT_TYPE_VECTOR4;
      alignas(8) float buf[4] = {decl.default_[0], decl.default_[1], decl.default_[2],
                                 decl.default_[3]};
      g_iface.get_variant_from_type_constructor(t)(v->data, buf);
      return v;
    }
    case UniformDecl::Kind::None:
      return nullptr;
  }
  return nullptr;
}

// --- PM5: the particle_process_material builtin and the pre-draw pump -----------------------

struct PpmBinds {
  bool tried = false;
  bool ok = false;
  GDExtensionMethodBindPtr get_process_material = nullptr;  // GPUParticles2D
  GDExtensionMethodBindPtr get_emission_shape = nullptr;
  GDExtensionMethodBindPtr get_particle_flag = nullptr;
  GDExtensionMethodBindPtr get_param_texture = nullptr;
  GDExtensionMethodBindPtr get_color_ramp = nullptr;
  GDExtensionMethodBindPtr get_color_initial_ramp = nullptr;
  GDExtensionMethodBindPtr get_alpha_curve = nullptr;
  GDExtensionMethodBindPtr get_emission_curve = nullptr;
  GDExtensionMethodBindPtr get_velocity_limit_curve = nullptr;
  GDExtensionMethodBindPtr get_emission_color_texture = nullptr;
  GDExtensionMethodBindPtr get_sub_emitter_mode = nullptr;
  GDExtensionMethodBindPtr is_attractor_interaction_enabled = nullptr;
  GDExtensionMethodBindPtr get_collision_mode = nullptr;
  GDExtensionMethodBindPtr is_collision_using_scale = nullptr;
  GDExtensionMethodBindPtr get_turbulence_enabled = nullptr;
  GDExtensionMethodBindPtr resource_get_rid = nullptr;
  void *tag_gpu_particles = nullptr;
  void *tag_ppm = nullptr;
  void *tag_curve_xyz = nullptr;
};
PpmBinds g_ppm;
std::mutex g_ppm_mutex;
PpmStats g_ppm_stats;

bool ppm_binds() {
  if (g_ppm.tried) {
    return g_ppm.ok;
  }
  g_ppm.tried = true;
  if (g_iface.object_method_bind_ptrcall == nullptr || g_iface.classdb_get_class_tag == nullptr ||
      g_iface.object_cast_to == nullptr || g_iface.ref_get_object == nullptr) {
    return false;
  }
  const char *ppm = "ParticleProcessMaterial";
  g_ppm.get_process_material = method_bind("GPUParticles2D", "get_process_material", 5934680LL);
  g_ppm.get_emission_shape = method_bind(ppm, "get_emission_shape", 3719733018LL);
  g_ppm.get_particle_flag = method_bind(ppm, "get_particle_flag", 3895316907LL);
  g_ppm.get_param_texture = method_bind(ppm, "get_param_texture", 3489372978LL);
  g_ppm.get_color_ramp = method_bind(ppm, "get_color_ramp", 3635182373LL);
  g_ppm.get_color_initial_ramp = method_bind(ppm, "get_color_initial_ramp", 3635182373LL);
  g_ppm.get_alpha_curve = method_bind(ppm, "get_alpha_curve", 3635182373LL);
  g_ppm.get_emission_curve = method_bind(ppm, "get_emission_curve", 3635182373LL);
  g_ppm.get_velocity_limit_curve = method_bind(ppm, "get_velocity_limit_curve", 3635182373LL);
  g_ppm.get_emission_color_texture = method_bind(ppm, "get_emission_color_texture", 3635182373LL);
  g_ppm.get_sub_emitter_mode = method_bind(ppm, "get_sub_emitter_mode", 2399052877LL);
  g_ppm.is_attractor_interaction_enabled =
      method_bind(ppm, "is_attractor_interaction_enabled", 36873697LL);
  g_ppm.get_collision_mode = method_bind(ppm, "get_collision_mode", 139371864LL);
  g_ppm.is_collision_using_scale = method_bind(ppm, "is_collision_using_scale", 36873697LL);
  g_ppm.get_turbulence_enabled = method_bind(ppm, "get_turbulence_enabled", 36873697LL);
  g_ppm.resource_get_rid = method_bind("Resource", "get_rid", 2944877500LL);
  g_ppm.tag_gpu_particles = Tags::tag("GPUParticles2D");
  g_ppm.tag_ppm = Tags::tag(ppm);
  g_ppm.tag_curve_xyz = Tags::tag("CurveXYZTexture");
  g_ppm.ok = g_ppm.get_process_material != nullptr && g_ppm.get_emission_shape != nullptr &&
             g_ppm.get_particle_flag != nullptr && g_ppm.get_param_texture != nullptr &&
             g_ppm.get_color_ramp != nullptr && g_ppm.get_color_initial_ramp != nullptr &&
             g_ppm.get_alpha_curve != nullptr && g_ppm.get_emission_curve != nullptr &&
             g_ppm.get_velocity_limit_curve != nullptr &&
             g_ppm.get_emission_color_texture != nullptr &&
             g_ppm.get_sub_emitter_mode != nullptr &&
             g_ppm.is_attractor_interaction_enabled != nullptr &&
             g_ppm.get_collision_mode != nullptr && g_ppm.is_collision_using_scale != nullptr &&
             g_ppm.get_turbulence_enabled != nullptr && g_ppm.resource_get_rid != nullptr &&
             g_ppm.tag_gpu_particles != nullptr && g_ppm.tag_ppm != nullptr;
  return g_ppm.ok;
}

std::int64_t ppm_int(GDExtensionMethodBindPtr bind, void *object, const std::int64_t *arg) {
  std::int64_t out = 0;
  const GDExtensionConstTypePtr args[1] = {arg};
  g_iface.object_method_bind_ptrcall(bind, object, arg != nullptr ? args : nullptr, &out);
  return out;
}

bool ppm_bool(GDExtensionMethodBindPtr bind, void *object, const std::int64_t *arg) {
  std::uint8_t out = 0;
  const GDExtensionConstTypePtr args[1] = {arg};
  g_iface.object_method_bind_ptrcall(bind, object, arg != nullptr ? args : nullptr, &out);
  return out != 0;
}

// The uniforms sent by ParticleProcessMaterial's setters in Godot 4.5.1 and
// 4.7.2. Names are the shader_names strings, and argument indices are Parameter.
enum class PpmValueKind { Float, Double, Vector3, Color, Bool, Int, Texture };
enum class PpmConversion { Identity, Gravity, NoiseScale, Inverse };
// The constructor does not send these three initial values.
enum class PpmInitial { Sent, ScaleMin, ScaleMax, PointCount };
struct PpmValueRow {
  const char *uniform;
  const char *getter;
  std::int64_t hash;
  std::int64_t argument;
  PpmValueKind kind;
  PpmConversion conversion;
  bool optional = false;  // added after 4.5.1
  PpmInitial initial = PpmInitial::Sent;
};
using Kind = PpmValueKind;
using Conversion = PpmConversion;
constexpr PpmValueRow kPpmValues[] = {
    {"direction", "get_direction", 3360562783LL, -1, Kind::Vector3, Conversion::Identity},
    {"spread", "get_spread", 1740695150LL, -1, Kind::Float, Conversion::Identity},
    {"flatness", "get_flatness", 1740695150LL, -1, Kind::Float, Conversion::Identity},
    {"velocity_pivot", "get_velocity_pivot", 3783033775LL, -1, Kind::Vector3, Conversion::Identity},
    {"initial_linear_velocity_min", "get_param_min", 3903786503LL, 0, Kind::Float, Conversion::Identity},
    {"initial_linear_velocity_max", "get_param_max", 3903786503LL, 0, Kind::Float, Conversion::Identity},
    {"angular_velocity_min", "get_param_min", 3903786503LL, 1, Kind::Float, Conversion::Identity},
    {"angular_velocity_max", "get_param_max", 3903786503LL, 1, Kind::Float, Conversion::Identity},
    {"orbit_velocity_min", "get_param_min", 3903786503LL, 2, Kind::Float, Conversion::Identity},
    {"orbit_velocity_max", "get_param_max", 3903786503LL, 2, Kind::Float, Conversion::Identity},
    {"linear_accel_min", "get_param_min", 3903786503LL, 3, Kind::Float, Conversion::Identity},
    {"linear_accel_max", "get_param_max", 3903786503LL, 3, Kind::Float, Conversion::Identity},
    {"radial_accel_min", "get_param_min", 3903786503LL, 4, Kind::Float, Conversion::Identity},
    {"radial_accel_max", "get_param_max", 3903786503LL, 4, Kind::Float, Conversion::Identity},
    {"tangent_accel_min", "get_param_min", 3903786503LL, 5, Kind::Float, Conversion::Identity},
    {"tangent_accel_max", "get_param_max", 3903786503LL, 5, Kind::Float, Conversion::Identity},
    {"damping_min", "get_param_min", 3903786503LL, 6, Kind::Float, Conversion::Identity},
    {"damping_max", "get_param_max", 3903786503LL, 6, Kind::Float, Conversion::Identity},
    {"initial_angle_min", "get_param_min", 3903786503LL, 7, Kind::Float, Conversion::Identity},
    {"initial_angle_max", "get_param_max", 3903786503LL, 7, Kind::Float, Conversion::Identity},
    {"scale_min", "get_param_min", 3903786503LL, 8, Kind::Float, Conversion::Identity},
    {"scale_max", "get_param_max", 3903786503LL, 8, Kind::Float, Conversion::Identity},
    {"hue_variation_min", "get_param_min", 3903786503LL, 9, Kind::Float, Conversion::Identity},
    {"hue_variation_max", "get_param_max", 3903786503LL, 9, Kind::Float, Conversion::Identity},
    {"anim_speed_min", "get_param_min", 3903786503LL, 10, Kind::Float, Conversion::Identity},
    {"anim_speed_max", "get_param_max", 3903786503LL, 10, Kind::Float, Conversion::Identity},
    {"anim_offset_min", "get_param_min", 3903786503LL, 11, Kind::Float, Conversion::Identity},
    {"anim_offset_max", "get_param_max", 3903786503LL, 11, Kind::Float, Conversion::Identity},
    {"turbulence_influence_min", "get_param_min", 3903786503LL, 13, Kind::Float, Conversion::Identity},
    {"turbulence_influence_max", "get_param_max", 3903786503LL, 13, Kind::Float, Conversion::Identity},
    {"turbulence_initial_displacement_min", "get_param_min", 3903786503LL, 14, Kind::Float, Conversion::Identity},
    {"turbulence_initial_displacement_max", "get_param_max", 3903786503LL, 14, Kind::Float, Conversion::Identity},
    {"radial_velocity_min", "get_param_min", 3903786503LL, 15, Kind::Float, Conversion::Identity},
    {"radial_velocity_max", "get_param_max", 3903786503LL, 15, Kind::Float, Conversion::Identity},
    {"directional_velocity_min", "get_param_min", 3903786503LL, 16, Kind::Float, Conversion::Identity},
    {"directional_velocity_max", "get_param_max", 3903786503LL, 16, Kind::Float, Conversion::Identity},
    {"scale_over_velocity_max", "get_param_max", 3903786503LL, 17, Kind::Float, Conversion::Identity, false, PpmInitial::ScaleMax},
    {"scale_over_velocity_min", "get_param_min", 3903786503LL, 17, Kind::Float, Conversion::Identity, false, PpmInitial::ScaleMin},
    {"angular_velocity_texture", "get_param_texture", 3489372978LL, 1, Kind::Texture, Conversion::Identity},
    {"orbit_velocity_curve", "get_param_texture", 3489372978LL, 2, Kind::Texture, Conversion::Identity},
    {"linear_accel_texture", "get_param_texture", 3489372978LL, 3, Kind::Texture, Conversion::Identity},
    {"radial_accel_texture", "get_param_texture", 3489372978LL, 4, Kind::Texture, Conversion::Identity},
    {"tangent_accel_texture", "get_param_texture", 3489372978LL, 5, Kind::Texture, Conversion::Identity},
    {"damping_texture", "get_param_texture", 3489372978LL, 6, Kind::Texture, Conversion::Identity},
    {"angle_texture", "get_param_texture", 3489372978LL, 7, Kind::Texture, Conversion::Identity},
    {"scale_curve", "get_param_texture", 3489372978LL, 8, Kind::Texture, Conversion::Identity},
    {"hue_rot_curve", "get_param_texture", 3489372978LL, 9, Kind::Texture, Conversion::Identity},
    {"animation_speed_curve", "get_param_texture", 3489372978LL, 10, Kind::Texture, Conversion::Identity},
    {"animation_offset_curve", "get_param_texture", 3489372978LL, 11, Kind::Texture, Conversion::Identity},
    {"turbulence_influence_over_life", "get_param_texture", 3489372978LL, 12, Kind::Texture, Conversion::Identity},
    {"radial_velocity_curve", "get_param_texture", 3489372978LL, 15, Kind::Texture, Conversion::Identity},
    {"directional_velocity_curve", "get_param_texture", 3489372978LL, 16, Kind::Texture, Conversion::Identity},
    {"scale_over_velocity_curve", "get_param_texture", 3489372978LL, 17, Kind::Texture, Conversion::Identity},
    {"color_value", "get_color", 3444240500LL, -1, Kind::Color, Conversion::Identity},
    {"color_ramp", "get_color_ramp", 3635182373LL, -1, Kind::Texture, Conversion::Identity},
    {"color_initial_ramp", "get_color_initial_ramp", 3635182373LL, -1, Kind::Texture, Conversion::Identity},
    {"alpha_curve", "get_alpha_curve", 3635182373LL, -1, Kind::Texture, Conversion::Identity},
    {"emission_curve", "get_emission_curve", 3635182373LL, -1, Kind::Texture, Conversion::Identity},
    {"velocity_limit_curve", "get_velocity_limit_curve", 3635182373LL, -1, Kind::Texture, Conversion::Identity},
    {"emission_sphere_radius", "get_emission_sphere_radius", 1740695150LL, -1, Kind::Float, Conversion::Identity},
    {"emission_box_extents", "get_emission_box_extents", 3360562783LL, -1, Kind::Vector3, Conversion::Identity},
    {"emission_texture_points", "get_emission_point_texture", 3635182373LL, -1, Kind::Texture, Conversion::Identity},
    {"emission_texture_normal", "get_emission_normal_texture", 3635182373LL, -1, Kind::Texture, Conversion::Identity},
    {"emission_texture_color", "get_emission_color_texture", 3635182373LL, -1, Kind::Texture, Conversion::Identity},
    {"emission_texture_point_count", "get_emission_point_count", 3905245786LL, -1, Kind::Int, Conversion::Identity, false, PpmInitial::PointCount},
    {"emission_ring_axis", "get_emission_ring_axis", 3360562783LL, -1, Kind::Vector3, Conversion::Identity},
    {"emission_ring_height", "get_emission_ring_height", 1740695150LL, -1, Kind::Float, Conversion::Identity},
    {"emission_ring_radius", "get_emission_ring_radius", 1740695150LL, -1, Kind::Float, Conversion::Identity},
    {"emission_ring_inner_radius", "get_emission_ring_inner_radius", 1740695150LL, -1, Kind::Float, Conversion::Identity},
    {"emission_ring_cone_angle", "get_emission_ring_cone_angle", 1740695150LL, -1, Kind::Float, Conversion::Identity},
    {"emission_shape_offset", "get_emission_shape_offset", 3360562783LL, -1, Kind::Vector3, Conversion::Identity},
    {"emission_shape_scale", "get_emission_shape_scale", 3360562783LL, -1, Kind::Vector3, Conversion::Identity},
    {"turbulence_enabled", "get_turbulence_enabled", 36873697LL, -1, Kind::Bool, Conversion::Identity},
    {"turbulence_noise_strength", "get_turbulence_noise_strength", 1740695150LL, -1, Kind::Float, Conversion::Identity},
    {"turbulence_noise_speed_random", "get_turbulence_noise_speed_random", 1740695150LL, -1, Kind::Float, Conversion::Identity},
    {"turbulence_noise_speed", "get_turbulence_noise_speed", 3360562783LL, -1, Kind::Vector3, Conversion::Identity},
    {"lifetime_randomness", "get_lifetime_randomness", 1740695150LL, -1, Kind::Double, Conversion::Identity},
    {"sub_emitter_amount_at_end", "get_sub_emitter_amount_at_end", 3905245786LL, -1, Kind::Int, Conversion::Identity},
    {"sub_emitter_amount_at_collision", "get_sub_emitter_amount_at_collision", 3905245786LL, -1, Kind::Int, Conversion::Identity},
    {"sub_emitter_amount_at_start", "get_sub_emitter_amount_at_start", 3905245786LL, -1, Kind::Int, Conversion::Identity},
    {"sub_emitter_keep_velocity", "get_sub_emitter_keep_velocity", 36873697LL, -1, Kind::Bool, Conversion::Identity},
    {"collision_friction", "get_collision_friction", 1740695150LL, -1, Kind::Float, Conversion::Identity},
    {"collision_bounce", "get_collision_bounce", 1740695150LL, -1, Kind::Float, Conversion::Identity},
    {"inherit_emitter_velocity_ratio", "get_inherit_velocity_ratio", 191475506LL, -1, Kind::Double, Conversion::Identity},
    {"gravity", "get_gravity", 3360562783LL, -1, Kind::Vector3, Conversion::Gravity},
    {"turbulence_noise_scale", "get_turbulence_noise_scale", 1740695150LL, -1, Kind::Float, Conversion::NoiseScale},
    {"sub_emitter_frequency", "get_sub_emitter_frequency", 1740695150LL, -1, Kind::Double, Conversion::Inverse},
    {"scale_3d_min", "get_scale_3d_min", 3360562783LL, -1, Kind::Vector3, Conversion::Identity, true},
    {"scale_3d_max", "get_scale_3d_max", 3360562783LL, -1, Kind::Vector3, Conversion::Identity, true},
    {"rotation_3d_min", "get_rotation_3d_min", 3360562783LL, -1, Kind::Vector3, Conversion::Identity, true},
    {"rotation_3d_max", "get_rotation_3d_max", 3360562783LL, -1, Kind::Vector3, Conversion::Identity, true},
    {"rotation_velocity_3d_min", "get_rotation_velocity_3d_min", 3360562783LL, -1, Kind::Vector3, Conversion::Identity, true},
    {"rotation_velocity_3d_max", "get_rotation_velocity_3d_max", 3360562783LL, -1, Kind::Vector3, Conversion::Identity, true},
    {"rotation_velocity_3d_curve", "get_rotation_velocity_3d_curve", 3635182373LL, -1, Kind::Texture, Conversion::Identity, true},
};

std::unique_ptr<VariantSlot> ppm_value(const PpmValueRow &row, GDExtensionMethodBindPtr bind,
                                       void *material) {
  const GDExtensionConstTypePtr arg[] = {&row.argument};
  const auto args = row.argument >= 0 ? arg : nullptr;
  if (row.kind == Kind::Texture) {
    RefSlot texture;
    g_iface.object_method_bind_ptrcall(bind, material, args, &texture.slot);
    if (!texture.object()) return nullptr;  // NIL erases the parameter in the registry
    std::uint64_t rid = 0;
    g_iface.object_method_bind_ptrcall(g_ppm.resource_get_rid, texture.object(), nullptr, &rid);
    return server_texture_value(texture.object(), rid);
  }
  auto value = std::make_unique<VariantSlot>();
  switch (row.kind) {
    case Kind::Float:
    case Kind::Double: {
      double number = 0;
      g_iface.object_method_bind_ptrcall(bind, material, args, &number);
      if (row.conversion == Conversion::NoiseScale) {
        constexpr float frequency = 4.0f, maximum = 10.0f, exponent = 0.25f;
        const float rescale = frequency / std::pow(maximum, exponent);
        number = std::pow(static_cast<float>(number), exponent) * rescale - frequency;
      } else if (row.conversion == Conversion::Inverse) {
        number = 1.0 / number;
      } else if (row.kind == Kind::Float) {
        number = static_cast<float>(number);
      }
      g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_FLOAT)(value->data, &number);
      break;
    }
    case Kind::Vector3:
    case Kind::Color: {
      float components[4] = {};
      g_iface.object_method_bind_ptrcall(bind, material, args, components);
      if (row.conversion == Conversion::Gravity && components[0] == 0 &&
          components[1] == 0 && components[2] == 0) {
        components[1] = -0.000001f;
      }
      const auto type = row.kind == Kind::Vector3 ? GDEXTENSION_VARIANT_TYPE_VECTOR3
                                                 : GDEXTENSION_VARIANT_TYPE_COLOR;
      g_iface.get_variant_from_type_constructor(type)(value->data, components);
      break;
    }
    case Kind::Bool: {
      GDExtensionBool enabled = 0;
      g_iface.object_method_bind_ptrcall(bind, material, args, &enabled);
      g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_BOOL)(value->data, &enabled);
      break;
    }
    case Kind::Int: {
      std::int64_t number = 0;
      g_iface.object_method_bind_ptrcall(bind, material, args, &number);
      g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_INT)(value->data, &number);
      break;
    }
    case Kind::Texture:
      break;
  }
  return value;
}

// A Ref<Texture2D> getter: whether it returns a valid texture (and, with `tag`, of that class).
bool ppm_texture(GDExtensionMethodBindPtr bind, void *object, const std::int64_t *arg,
                 void *tag = nullptr) {
  RefSlot slot;
  const GDExtensionConstTypePtr args[1] = {arg};
  g_iface.object_method_bind_ptrcall(bind, object, arg != nullptr ? args : nullptr, &slot.slot);
  void *texture = slot.object();
  return texture != nullptr && (tag == nullptr || as(texture, tag) != nullptr);
}

// ParticleProcessMaterial::_compute_key (scene/resources/particle_process_material.h:158-188).
rs2::BuiltinParticleProcessMaterial ppm_key(void *m) {
  rs2::BuiltinParticleProcessMaterial k;
  k.color_ramp = ppm_texture(g_ppm.get_color_ramp, m, nullptr);
  const std::int64_t shape = ppm_int(g_ppm.get_emission_shape, m, nullptr);
  k.emission_shape = static_cast<std::uint8_t>(shape >= 0 && shape < rs2::kPpmEmissionShapes ? shape
                                                                                              : 0);
  k.emission_color_texture =
      shape >= 4 /* EMISSION_SHAPE_POINTS */ &&
      ppm_texture(g_ppm.get_emission_color_texture, m, nullptr);
  const std::int64_t sub = ppm_int(g_ppm.get_sub_emitter_mode, m, nullptr);
  k.sub_emitter = static_cast<std::uint8_t>(sub >= 0 && sub < rs2::kPpmSubEmitterModes ? sub : 0);
  const std::int64_t collision = ppm_int(g_ppm.get_collision_mode, m, nullptr);
  k.collision = static_cast<std::uint8_t>(
      collision >= 0 && collision < rs2::kPpmCollisionModes ? collision : 0);
  k.attractor = ppm_bool(g_ppm.is_attractor_interaction_enabled, m, nullptr);
  k.collision_scale = ppm_bool(g_ppm.is_collision_using_scale, m, nullptr);
  k.turbulence = ppm_bool(g_ppm.get_turbulence_enabled, m, nullptr);
  k.velocity_limit_curve = ppm_texture(g_ppm.get_velocity_limit_curve, m, nullptr);
  k.alpha_curve = ppm_texture(g_ppm.get_alpha_curve, m, nullptr);
  k.emission_curve = ppm_texture(g_ppm.get_emission_curve, m, nullptr);
  k.color_initial_ramp = ppm_texture(g_ppm.get_color_initial_ramp, m, nullptr);
  const std::int64_t orbit = 2;  // PARAM_ORBIT_VELOCITY
  k.orbit_velocity_curve_xyz = g_ppm.tag_curve_xyz != nullptr &&
                               ppm_texture(g_ppm.get_param_texture, m, &orbit, g_ppm.tag_curve_xyz);
  for (std::int64_t i = 0; i < rs2::kPpmParamCount; ++i) {
    if (ppm_texture(g_ppm.get_param_texture, m, &i)) {
      k.textures |= 1u << i;
    }
  }
  for (std::int64_t i = 0; i < rs2::kPpmFlagCount; ++i) {
    if (ppm_bool(g_ppm.get_particle_flag, m, &i)) {
      k.particle_flags |= 1u << i;
    }
  }
  return k;
}

// The pre-draw pump's callable and flag.
alignas(8) unsigned char g_pump_callable[16] = {};
bool g_pump_made = false;
bool g_pump_connected = false;
int g_pump_userdata = 0;
std::atomic<bool> g_pump_fired{false};
std::atomic<bool> g_pump_emitting{false};
GDExtensionMethodBindPtr g_pump_connect = nullptr;
GDExtensionMethodBindPtr g_pump_disconnect = nullptr;
GDExtensionMethodBindPtr g_pump_emit = nullptr;

void pump_call(void * /*userdata*/, const GDExtensionConstVariantPtr * /*args*/,
               GDExtensionInt /*count*/, GDExtensionVariantPtr /*ret*/,
               GDExtensionCallError *error) {
  if (error != nullptr) {
    error->error = GDEXTENSION_CALL_OK;
  }
  predraw_pump_seen();
}

// LATE-PPM: a synthetic process shader's capture-reserved RID and code. An engine whose
// ParticleProcessMaterial assigns its shader outside get_rid() (MegaDot 4.5.1.m.12) names no
// shader to the duplicate, and no server getter returns a material's shader
// (Material.get_shader_rid is not bound). The particle_process_material
// builtin key, though, is readable from the material's own getters (ppm_key), so a synthetic
// `particles` shader carrying that key is adopted under a reserved RID (the top two bits set, which
// no 31-bit-validator RID takes) and re-keyed if a hooked call ever names the engine's RID. A
// builtin-driven receiver (GSW) then simulates and draws the emitter; the GL receivers still draw
// nothing (a Forward+ host's process shader is RD-only, PM7 follow-up 1), as before the fix.
// LATE-CMBT reuses the same reserved-RID synthetic shader to key a post-arm process material whose
// material_create_from_shader / material_set_shader named a pre-arm shader RID.
constexpr std::uint64_t kSyntheticPpmShader = (1ull << 63) | (1ull << 62);
// FOG-U: the synthetic code also declares the process shader's always-declared default-valued
// uniforms (the stock 4.5.1 `particle_process_material` code declares these with a default and no
// property setter ever sets them), so the shader-aware read supplies their declared defaults when
// `material_get_param` has no value. The builtin-driven receivers ignore the code (they simulate
// from the builtin key), so the extra declarations change nothing for them.
const char kPpmSyntheticCode[] =
    "shader_type particles;\n\n"
    "// Synthetic: this engine assigns the process material's shader outside get_rid().\n"
    "uniform float inherit_emitter_velocity_ratio = 0.0;\n"
    "uniform vec3 emission_shape_offset = vec3(0.0);\n"
    "uniform vec3 emission_shape_scale = vec3(1.0);\n"
    "uniform vec3 velocity_pivot = vec3(0.0);\n"
    "void process() {\n"
    "\tfloat _t = TIME;\n"
    "}\n";

std::uint64_t adopt_ppm_builtin(void *material);  // PM7, below

// LAR4: whether the shader the registry recorded for material `rid` is itself registered (a
// shader made under the hooks, which the registry adopts with its real code).
bool material_shader_registered(std::uint64_t rid) {
  if (!rs::registry_on()) {
    return false;
  }
  rs::RegistryMaterial reg;
  rs::RegistryKind kind = rs::RegistryKind::Texture2d;
  return rs::registry_material(rid, &reg) && reg.shader != 0 &&
         rs::registry_lookup(reg.shader, &kind) && kind == rs::RegistryKind::Shader;
}
}  // namespace

// LATE-RES (gap #5): at the frame boundary, after the LATE-CMBT loop. Defined after the PM7
// helpers it uses (pta_process_material, adopt_ppm).
void adopt_particles_resolve_unknown_material(
    const std::vector<Mirror::PpmUnknownMaterialCandidate> &candidates);

std::uint64_t ppm_key_bits(const rs2::BuiltinParticleProcessMaterial &k) {
  // 40 bits, each field in its own range (ppm_key clamps the enums), so two keys share a synthetic
  // RID exactly when they are equal -- materials on one key share one entry, as the engine's
  // shader_map does, and a hit never needs a key comparison.
  std::uint64_t bits = 0;
  int at = 0;
  auto put = [&bits, &at](std::uint64_t value, int width) {
    bits |= (value & ((1ull << width) - 1)) << at;
    at += width;
  };
  put(k.emission_shape, 3);                     // < kPpmEmissionShapes (7)
  put(k.particle_flags, rs2::kPpmFlagCount);    // 4
  put(k.textures, rs2::kPpmParamCount);         // 18
  put(k.color_ramp ? 1 : 0, 1);
  put(k.color_initial_ramp ? 1 : 0, 1);
  put(k.alpha_curve ? 1 : 0, 1);
  put(k.emission_curve ? 1 : 0, 1);
  put(k.velocity_limit_curve ? 1 : 0, 1);
  put(k.orbit_velocity_curve_xyz ? 1 : 0, 1);
  put(k.emission_color_texture ? 1 : 0, 1);
  put(k.sub_emitter, 3);                        // < kPpmSubEmitterModes (5)
  put(k.attractor ? 1 : 0, 1);
  put(k.collision, 2);                          // < kPpmCollisionModes (3)
  put(k.collision_scale ? 1 : 0, 1);
  put(k.turbulence ? 1 : 0, 1);
  return bits;  // at == 40: far below the two reserved top bits
}
static_assert(rs2::kPpmEmissionShapes <= 8 && rs2::kPpmSubEmitterModes <= 8 &&
                  rs2::kPpmCollisionModes <= 4 && rs2::kPpmFlagCount + rs2::kPpmParamCount <= 32,
              "ppm_key_bits: a builtin key field outgrew its width");

void adopt_particles_resolve() {
  if (!mirror_enabled()) {
    return;
  }
  Mirror &m = mirror_instance();
  // the mirror's queue replaces the ppm epoch. A
  // frame that queued nothing costs this one atomic load; otherwise only the queued emitters are
  // looked at (rs_mirror.h take_ppm_candidates).
  if (!m.has_pending_ppm() || !m.particles_options().enabled || !ppm_binds()) {
    return;
  }
  const Mirror::PpmResolveCandidates candidates = m.take_ppm_candidates();
  {
    std::lock_guard<std::mutex> lock(g_ppm_mutex);
    ++g_ppm_stats.drains;
  }
  bool program_found = false;
  for (const Mirror::PpmCandidate &c : candidates.builtin) {
    bool done = false;
    for (const auto &pair : c.pairs) {
      void *node = node_of(pair.second);
      if (node == nullptr || as(node, g_ppm.tag_gpu_particles) == nullptr) {
        continue;
      }
      RefSlot slot;
      g_iface.object_method_bind_ptrcall(g_ppm.get_process_material, node, nullptr, &slot.slot);
      void *material = slot.object();
      const bool generated = as(material, g_ppm.tag_ppm) != nullptr;
      if (!generated && as(material, g_mat_tags.shader_material) == nullptr) {
        continue;
      }
      std::uint64_t rid = 0;
      g_iface.object_method_bind_ptrcall(g_ppm.resource_get_rid, material, nullptr, &rid);
      if (rid != pair.first) {
        continue;
      }
      if (generated) {
        m.set_shader_ppm(c.shader_rid, ppm_key(material));
      } else {
        m.set_shader_particle_program(c.shader_rid);
        program_found = true;
      }
      std::lock_guard<std::mutex> lock(g_ppm_mutex);
      if (generated) ++g_ppm_stats.builtin_resolved;
      g_ppm_unresolved.erase(c.shader_rid);
      done = true;
      break;
    }
    if (!done) {
      std::lock_guard<std::mutex> lock(g_ppm_mutex);
      if (g_ppm_unresolved.insert(c.shader_rid).second) {
        ++g_ppm_stats.builtin_unresolved;
      }
    }
  }
  // The frame's regular global-verdict drain runs only in canvas2d sessions.
  if (program_found) hooks_log_global_verdicts();
  // Classifying captured resources needs no adoption. Recovering missing RIDs below does.
  if (!adopt_resources_active()) return;
  // LATE-CMBT: a post-arm process material whose material_create_from_shader / material_set_shader
  // named a shader RID the mirror does not know is `unknown-shader`. Key it through its
  // particle_process_material builtin: adopt a synthetic `particles` shader carrying the key, then
  // re-key the material to it, so a builtin-driven receiver simulates the emitter. LAR4: only for a
  // shader older than the hooks (the residual). A registered shader is the registry's: the hook
  // sites and the material queue (adopt_materials_resolve, which runs first) adopt its real code,
  // so the material is left for them and never re-keyed to the placeholder.
  for (const auto &pair : candidates.unknown_shader) {
    if (material_shader_registered(pair.first)) {
      std::lock_guard<std::mutex> lock(g_ppm_mutex);
      ++g_ppm_stats.unknown_shader_registered;
      continue;
    }
    void *node = node_of(pair.second);
    if (node == nullptr || as(node, g_ppm.tag_gpu_particles) == nullptr) {
      continue;
    }
    RefSlot slot;
    g_iface.object_method_bind_ptrcall(g_ppm.get_process_material, node, nullptr, &slot.slot);
    void *material = slot.object();
    if (material == nullptr || as(material, g_ppm.tag_ppm) == nullptr) {
      continue;
    }
    std::uint64_t rid = 0;
    g_iface.object_method_bind_ptrcall(g_ppm.resource_get_rid, material, nullptr, &rid);
    if (rid != pair.first) {
      continue;
    }
    const std::uint64_t synth = adopt_ppm_builtin(material);
    if (synth == 0) {
      continue;  // no synthetic shader: the material stays unknown-shader
    }
    hooks_adopt_material_shader(pair.first, synth);
    std::lock_guard<std::mutex> lock(g_ppm_mutex);
    ++g_ppm_stats.unknown_shader_keyed;
  }
  // LATE-RES (gap #5): a pre-arm process material an emitter was given is `unknown-material` (its
  // material RID was never adopted). Adopt it through the node map and re-link the emitter.
  adopt_particles_resolve_unknown_material(candidates.unknown_material);
}

PpmStats adopt_particles_stats() {
  std::lock_guard<std::mutex> lock(g_ppm_mutex);
  PpmStats out = g_ppm_stats;
  // A shader counted unresolved and later keyed is resolved, not both.
  out.builtin_unresolved = g_ppm_unresolved.size();
  return out;
}

void predraw_pump_seen() {
  if (!g_pump_emitting.load(std::memory_order_acquire)) {
    g_pump_fired.store(true, std::memory_order_release);  // the engine's own emission
  }
}

bool predraw_pump_connect(std::string *why) {
  void *rs_singleton = singleton_object("RenderingServer");
  const bool plain_callable = g_iface.object_callbacks;
  ObjectCallable plain(plain_callable ? g_callback_target : nullptr, "_rs_pre_draw");
  g_pump_connect = method_bind("Object", "connect", plain_callable ? 1469446357LL : 1518946055LL);
  g_pump_disconnect = method_bind("Object", "disconnect", 1874754934LL);
  g_pump_emit = method_bind("Object", "emit_signal", 4047867050LL);
  if (rs_singleton == nullptr || g_pump_connect == nullptr || g_pump_emit == nullptr ||
      (plain_callable ? plain.ptr() == nullptr : g_iface.callable_custom_create2 == nullptr) ||
      g_iface.object_method_bind_call == nullptr ||
      g_iface.get_variant_from_type_constructor == nullptr) {
    *why = "predraw-pump-unavailable";
    return false;
  }
  if (!plain_callable && !g_pump_made) {
    GDExtensionCallableCustomInfo2 info;
    std::memset(&info, 0, sizeof(info));
    info.callable_userdata = &g_pump_userdata;
    info.token = g_iface.library;
    info.call_func = &pump_call;
    g_iface.callable_custom_create2(g_pump_callable, &info);
    g_pump_made = true;
  }
  StringName signal("frame_pre_draw");
  const std::int64_t flags = 0;
  const GDExtensionConstTypePtr args[3] = {
      signal.ptr(), plain_callable ? plain.ptr() : g_pump_callable, &flags};
  std::int64_t result = -1;
  g_iface.object_method_bind_ptrcall(g_pump_connect, rs_singleton, args, &result);
  g_pump_connected = result == 0;
  g_pump_fired.store(false);
  if (!g_pump_connected) {
    *why = "predraw-pump-connect-failed";
  }
  return g_pump_connected;
}

void predraw_pump_disconnect() {
  if (g_root_finalized) {
    g_pump_connected = false;
    return;
  }
  void *rs_singleton = singleton_object("RenderingServer");
  if (!g_pump_connected || rs_singleton == nullptr || g_pump_disconnect == nullptr) {
    return;
  }
  StringName signal("frame_pre_draw");
  ObjectCallable plain(g_iface.object_callbacks ? g_callback_target : nullptr, "_rs_pre_draw");
  const GDExtensionConstTypePtr args[2] = {
      signal.ptr(), g_iface.object_callbacks ? plain.ptr() : g_pump_callable};
  g_iface.object_method_bind_ptrcall(g_pump_disconnect, rs_singleton, args, nullptr);
  g_pump_connected = false;
}

bool predraw_pump_emitting() { return g_pump_emitting.load(std::memory_order_acquire); }

bool predraw_pump_frame() {
  if (!g_pump_connected) {
    return false;
  }
  if (predraw_pump_emitting()) {
    return false;  // a handler of this pump's own signal forced a draw, which closed an iteration
  }
  if (g_pump_fired.exchange(false, std::memory_order_acq_rel)) {
    return false;  // the engine drew this iteration (RenderingServer::draw emitted it)
  }
  void *rs_singleton = singleton_object("RenderingServer");
  if (rs_singleton == nullptr) {
    return false;
  }
  StringName signal("frame_pre_draw");
  VariantSlot name;
  g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME)(name.data,
                                                                                  const_cast<void *>(signal.ptr()));
  const GDExtensionConstVariantPtr args[1] = {name.data};
  VariantSlot ret;
  GDExtensionCallError error;
  std::memset(&error, 0, sizeof(error));
  g_pump_emitting.store(true, std::memory_order_release);
  g_iface.object_method_bind_call(g_pump_emit, rs_singleton, args, 1, ret.data, &error);
  g_pump_emitting.store(false, std::memory_order_release);
  return error.error == GDEXTENSION_CALL_OK;
}

namespace {
// --- PM7: pre-arm GPUParticles2D emitters --------------

// LAR5: the emitter itself is adopted from the registry (no getter); these binds serve only the
// residual process-material reads (pta_process_material, adopt_ppm's FOG-U read-back), whose
// material comes from the drawing node.
struct PtaBinds {
  bool tried = false;
  bool ok = false;
  GDExtensionMethodBindPtr process_material = nullptr, resource_get_rid = nullptr,
                           material_get_param = nullptr;
  void *tag_gpu_particles = nullptr, *tag_ppm = nullptr, *tag_resource = nullptr;
};
PtaBinds g_pta;

bool pta_binds() {
  if (g_pta.tried) {
    return g_pta.ok;
  }
  g_pta.tried = true;
  if (g_iface.object_method_bind_ptrcall == nullptr || g_iface.classdb_get_class_tag == nullptr ||
      g_iface.object_cast_to == nullptr || g_iface.ref_get_object == nullptr) {
    return false;
  }
  // 4.5.1's hashes (extension_api.json).
  g_pta.process_material = method_bind("GPUParticles2D", "get_process_material", 5934680LL);
  g_pta.resource_get_rid = method_bind("Resource", "get_rid", 2944877500LL);
  g_pta.material_get_param = method_bind("RenderingServer", "material_get_param", 2621281810LL);
  g_pta.tag_gpu_particles = Tags::tag("GPUParticles2D");
  g_pta.tag_ppm = Tags::tag("ParticleProcessMaterial");
  g_pta.tag_resource = Tags::tag("Resource");
  g_pta.ok = g_pta.tag_gpu_particles != nullptr && g_pta.tag_resource != nullptr &&
             g_pta.process_material != nullptr && g_pta.resource_get_rid != nullptr &&
             g_pta.material_get_param != nullptr;
  return g_pta.ok;
}

template <typename F>
void pta_stat(F f) {
  std::lock_guard<std::mutex> lock(g_pta_mutex);
  f(g_pta_stats);
}

std::uint64_t pta_rid(void *resource) {
  std::uint64_t out = 0;
  g_iface.object_method_bind_ptrcall(g_pta.resource_get_rid, resource, nullptr, &out);
  return out;
}

// Adopts (or returns) the synthetic process shader for `material`'s builtin key: a `particles`
// shader with the particle_process_material builtin, under a reserved RID. 0 when the key cannot be
// read or the shader cannot be adopted.
std::uint64_t adopt_ppm_builtin(void *material) {
  if (!ppm_binds()) {
    return 0;
  }
  const rs2::BuiltinParticleProcessMaterial key = ppm_key(material);
  const std::uint64_t synth = kSyntheticPpmShader | ppm_key_bits(key);
  Mirror &m = mirror_instance();
  if (!m.knows_shader(synth)) {
    if (!hooks_adopt_shader(synth, kPpmSyntheticCode)) {
      return 0;
    }
    m.set_shader_ppm(synth, key);
    pta_stat([](EmitterAdoptStats &s) { ++s.ppm_shaders; });
  }
  return synth;
}
}  // namespace

namespace rs_adopt_impl {
// a pre-arm ParticleProcessMaterial (`material`,
// RID `rid`). PM7's duplicate trick is gone.
//   - Registered (made under the hooks): adopted from the registry, as any material (LAR3): the
//     shader material_set_shader named, with the code the server was given, and every recorded
//     parameter. No getter is read, so the dummy renderer's empty shader_get_code and NIL
//     material_get_param do not matter: a headless capture carries the real values.
//   - Older than the hooks (the residual, Q3), or registered with no recorded binding (a shader
//     older than the hooks, or registry-drop-binding): LATE-PPM's placeholder, a synthetic
//     `particles` shader carrying the material's particle_process_material builtin key (M17),
//     with any recorded values first, then the material's own getters and declared defaults.
// False: unknown-material stays.
// The registered branch of adopt_ppm, by RID alone (LAR5: an emitter adopted from the registry, and
// particles_set_process_material's reference site, have no material object): a registered process
// material with a recorded shader the registry can materialize, adopted as any material (LAR3).
// `*tried`: it was registered with such a shader (false: the caller falls to the residual).
bool adopt_ppm_registered(std::uint64_t rid, const rs::RegistryMaterial &reg, bool *tried) {
  *tried = false;
  if (reg.shader == 0 || !materialize_shader(reg.shader)) {
    return false;
  }
  *tried = true;
  if (!adopt_material_registered(rid, reg, false)) {
    pta_stat([](EmitterAdoptStats &s) { ++s.ppm_refused_material; });
    return false;
  }
  const std::uint32_t count = static_cast<std::uint32_t>(reg.params.size());
  pta_stat([count](EmitterAdoptStats &s) {
    ++s.ppm_materials;
    ++s.ppm_registry;
    s.ppm_params += count;
  });
  return true;
}
}  // namespace rs_adopt_impl

namespace {
bool adopt_ppm(void *material, std::uint64_t rid) {
  Mirror &m = mirror_instance();
  rs::RegistryMaterial reg;
  const bool registered = rs::registry_on() && rs::registry_material(rid, &reg);
  if (registered) {
    bool tried = false;
    const bool adopted = adopt_ppm_registered(rid, reg, &tried);
    if (tried) {
      return adopted;
    }
  }
  // The residual: no shader the mirror can name.
  pta_stat([](EmitterAdoptStats &s) { ++s.ppm_refused_no_shader; });
  const std::uint64_t shader = adopt_ppm_builtin(material);
  if (shader == 0) {
    return false;  // the builtin key could not be read
  }
  pta_stat([](EmitterAdoptStats &s) { ++s.ppm_builtin; });
  std::vector<std::unique_ptr<VariantSlot>> values;
  std::vector<AdoptParam> params;
  std::set<std::string> seen;
  bool scale_max_zero = false;
  if (registered) {
    for (const rs::RegistryParam &p : reg.params) {
      if (!seen.insert(p.name.str()).second) continue;
      params.push_back({p.name.str(), p.value.get()});
      if (p.name.str() == "scale_over_velocity_max" &&
          g_iface.variant_get_type(p.value.get()) == GDEXTENSION_VARIANT_TYPE_FLOAT) {
        double number = 0;
        g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_FLOAT)(&number, const_cast<void *>(p.value.get()));
        scale_max_zero = number == 0;
      }
    }
  }
  std::array<GDExtensionMethodBindPtr, std::size(kPpmValues)> binds{};
  GDExtensionGodotVersion2 version{};
  if (g_iface.get_godot_version2) g_iface.get_godot_version2(&version);
  const bool before_3d = version.major == 4 && version.minor <= 5;
  std::map<std::string, GDExtensionMethodBindPtr> getters;
  std::set<std::string> missing;
  for (std::size_t i = 0; i < binds.size(); ++i) {
    const auto &row = kPpmValues[i];
    if (row.optional && before_3d) continue;
    AdoptParam *recorded = nullptr;
    std::uint64_t recorded_rid = 0;
    if (seen.count(row.uniform)) {
      if (row.kind != Kind::Texture || !gl_texture_readback()) continue;
      auto p = std::find_if(params.begin(), params.end(),
                            [&](const AdoptParam &param) { return param.name == row.uniform; });
      if (p == params.end() || p->texture_proof != TextureProof::Unknown ||
          g_iface.variant_get_type(const_cast<void *>(p->variant)) != GDEXTENSION_VARIANT_TYPE_RID) continue;
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_RID)(
          &recorded_rid, const_cast<void *>(p->variant));
      if (!recorded_rid) continue;
      recorded = &*p;
    }
    auto [it, inserted] = getters.try_emplace(row.getter, nullptr);
    if (inserted) it->second = method_bind("ParticleProcessMaterial", row.getter, row.hash);
    if (recorded) {
      // Keep the hook's RID. The getter can prove its resource class only when the RIDs agree.
      if (it->second) {
        RefSlot texture;
        const GDExtensionConstTypePtr arg[] = {&row.argument};
        g_iface.object_method_bind_ptrcall(it->second, material, row.argument >= 0 ? arg : nullptr, &texture.slot);
        if (texture.object()) {
          std::uint64_t texture_rid = 0;
          g_iface.object_method_bind_ptrcall(g_ppm.resource_get_rid, texture.object(), nullptr, &texture_rid);
          if (texture_rid == recorded_rid) recorded->texture_proof = texture_resource_proof(texture.object(), recorded_rid);
        }
      }
      continue;
    }
    binds[i] = it->second;
    if (!binds[i] && !row.optional) missing.insert(row.getter);
  }
  void *rs_singleton = singleton_object("RenderingServer");
  const bool dummy = g_res_dummy_host.load(std::memory_order_relaxed);
  if (missing.empty()) {
    std::uint32_t read = 0;
    for (std::size_t i = 0; i < binds.size(); ++i) {
      if (!binds[i]) continue;
      const auto &row = kPpmValues[i];
      auto value = ppm_value(row, binds[i], material);
      ++read;
      if (!value) continue;
      if (row.initial != PpmInitial::Sent) {
        bool initial = false;
        if (row.initial == PpmInitial::PointCount) {
          std::int64_t number = 0;
          g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_INT)(&number, value->data);
          initial = number == 1;
        } else {
          double number = 0;
          g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_FLOAT)(&number, value->data);
          initial = number == 0;
          if (row.initial == PpmInitial::ScaleMax) scale_max_zero = initial;
        }
        if (initial) {
          if (!dummy && rs_singleton != nullptr) {
            auto override = std::make_unique<VariantSlot>();
            StringName name(row.uniform);
            const GDExtensionConstTypePtr args[] = {&rid, name.ptr()};
            g_iface.object_method_bind_ptrcall(g_pta.material_get_param, rs_singleton, args, override->data);
            if (override->type() == GDEXTENSION_VARIANT_TYPE_NIL) continue;
            value = std::move(override);
          } else if (dummy) {
            // The dummy cannot distinguish explicit zero from untouched zero. Preserve the
            // shader's scale range default (max 5), and keep the getter's point count.
            // ScaleMax is read before ScaleMin so a nonzero max retains a zero min.
            if (row.initial == PpmInitial::ScaleMax ||
                (row.initial == PpmInitial::ScaleMin && scale_max_zero)) continue;
          }
        }
      }
      seen.insert(row.uniform);
      params.push_back({row.uniform, value->data, value->texture_proof});
      values.push_back(std::move(value));
    }
    pta_stat([read](EmitterAdoptStats &s) { s.ppm_getter_values += read; });
  } else {
    pta_stat([count = missing.size()](EmitterAdoptStats &s) { s.ppm_getter_missing += count; });
  }
  // Retain the placeholder's declared-uniform fallback when a getter was unavailable:
  // read back from the server when it keeps a value, else use the declared default.
  std::string code;
  if (m.shader_code_of(shader, &code)) {
    for (const UniformDecl &u : scan_uniforms(code)) {
      if (!seen.insert(u.name).second) continue;
      auto v = std::make_unique<VariantSlot>();
      if (!registered && rs_singleton != nullptr) {
        StringName sn(u.name.c_str());
        const GDExtensionConstTypePtr a2[2] = {&rid, sn.ptr()};
        g_iface.object_method_bind_ptrcall(g_pta.material_get_param, rs_singleton, a2, v->data);
      }
      if (v->type() == GDEXTENSION_VARIANT_TYPE_NIL) {
        v = uniform_default_variant(u);
        if (v == nullptr) continue;
      }
      params.push_back({u.name, v->data});
      values.push_back(std::move(v));
    }
  }
  if (!hooks_adopt_material(rid, shader, params)) {
    if (!m.knows_material(rid)) pta_stat([](EmitterAdoptStats &s) { ++s.ppm_refused_material; });
    return m.knows_material(rid);
  }
  const std::uint32_t count = static_cast<std::uint32_t>(params.size());
  pta_stat([count](EmitterAdoptStats &s) {
    ++s.ppm_materials;
    s.ppm_params += count;
  });
  return true;
}

// The process material of `node`: its RID, adopted first when the mirror does not know it.
std::uint64_t pta_process_material(void *node) {
  RefSlot slot;
  g_iface.object_method_bind_ptrcall(g_pta.process_material, node, nullptr, &slot.slot);
  void *material = slot.object();
  if (material == nullptr) {
    return 0;
  }
  const std::uint64_t rid = pta_rid(material);
  Mirror &m = mirror_instance();
  if (rid == 0 || m.knows_material(rid)) {
    return rid;
  }
  if (is_refused(rid)) {
    return rid;  // refused before: still unknown-material, not read again
  }
  bool adopted = false;
  if (g_pta.tag_ppm != nullptr && as(material, g_pta.tag_ppm) != nullptr) {
    adopted = adopt_ppm(material, rid);
  } else {
    if (g_mat_tags.resource == nullptr) g_mat_tags.resolve();
    adopted = adopt_material_object(material, rid, false);
    if (adopted) pta_stat([](EmitterAdoptStats &s) { ++s.other_materials; });
  }
  if (!adopted && refuse(rid, Refusal::ProcessMaterial)) {
    std::lock_guard<std::mutex> lock(g_pta_mutex);
    ++g_pta_stats.ppm_refused;
  }
  return rid;  // an unknown one makes the entry unknown-material, as a hooked call would
}

// the adoption entry of a registered emitter, built from
// the registry's record alone: the configuration and floats as the engine's setters declared them,
// the trail poses the last particles_set_trail_bind_poses gave, the recorded draw passes, process
// material and subemitter. PM7's node getters, its collision-size and transform-align inferences
// and its thread-local draw note are gone.
Mirror::ParticlesAdopt pta_config(const rs::RegistryParticles &r) {
  Mirror::ParticlesAdopt a;
  a.mode_2d = r.mode_2d;
  a.emitting = r.emitting;
  a.one_shot = r.one_shot;
  a.interpolate = r.interpolate;
  a.fractional_delta = r.fractional_delta;
  a.local = r.local;
  a.trails = r.trails;
  a.amount = r.amount;
  a.fixed_fps = r.fixed_fps;
  a.draw_order = r.draw_order;
  a.transform_align = r.transform_align;
  a.seed = r.seed;
  a.material = r.process_material;
  a.passes = r.passes;
  a.floats.assign(r.floats.begin(), r.floats.end());
  a.floats.insert(a.floats.end(), r.poses.begin(), r.poses.end());
  return a;
}
}  // namespace

namespace rs_adopt_impl {
// materialize()'s RefKind::Particles on the main thread (its gates, the known check, the refused
// map and the off-main queue are materialize's).
void ref_particles(std::uint64_t particles) {
  Mirror &m = mirror_instance();
  const std::uint64_t t0 = now_ns();
  rs::RegistryParticles rec;
  if (!rs::registry_on() || !rs::registry_particles(particles, &rec)) {
    // F1: an emitter older than the hooks (or past the family's cap) has no record, and RS has no
    // particles getter: a typed refusal, `preload-particles`; its draws stay unknown-particles.
    if (refuse(particles, Refusal::Particles)) {
      std::lock_guard<std::mutex> lock(g_pta_mutex);
      ++g_pta_stats.refused;
      ++g_pta_stats.refused_preload_particles;
    }
    return;
  }
  // Dependencies first (design R4): the draw-pass meshes (G8r's read-back; the mesh family keeps
  // its getter) and a registered process material. A process material the registry cannot supply
  // (older than the hooks, or with no recorded binding) leaves the entry unknown-material, and the
  // mirror queues it for adopt_particles_resolve's LATE-RES re-link (M17's placeholder, the
  // residual).
  std::uint32_t meshes = 0;
  for (std::uint64_t mesh : rec.passes) {
    if (mesh == 0 || m.knows_mesh(mesh)) continue;
    materialize(mesh, RefKind::Mesh);
    if (m.knows_mesh(mesh)) ++meshes;
  }
  if (rec.process_material != 0) {
    materialize(rec.process_material, RefKind::ProcessMaterial);
  }
  void *server = nullptr;
  const GDExtensionConstTypePtr args[] = {&particles};
  if (rec.restart_on_adopt && !g_res_dummy_host.load(std::memory_order_relaxed)) {
    server = singleton_object("RenderingServer");
    if (server == nullptr) return;
    // A completed one-shot must stay completed: the server may have stopped it internally.
    ptrcall(kRsParticlesGetEmitting, server, args, &rec.emitting);
  }
  Mirror::ParticlesAdopt a = pta_config(rec);
  bool waits = false;
  if (rec.subemitter != 0 && rec.subemitter != particles) {
    if (m.knows_particles(rec.subemitter)) {
      a.subemitter = rec.subemitter;
    } else {
      waits = true;  // linked when that emitter is adopted
    }
  }
  if (!hooks_adopt_particles(particles, a)) {
    return;
  }
  std::vector<std::uint64_t> parents;
  {
    std::lock_guard<std::mutex> lock(g_pta_mutex);
    if (waits) g_pta_sub_wait.emplace(rec.subemitter, particles);
    const auto range = g_pta_sub_wait.equal_range(particles);
    for (auto it = range.first; it != range.second; ++it) parents.push_back(it->second);
    g_pta_sub_wait.erase(range.first, range.second);
    ++g_pta_stats.emitters;
    g_pta_stats.meshes += meshes;
    if (a.subemitter != 0) ++g_pta_stats.subemitters;
  }
  for (std::uint64_t parent : parents) {
    if (m.knows_particles(parent)) {
      hooks_adopt_particles_subemitter(parent, particles);
      pta_stat([](EmitterAdoptStats &s) { ++s.subemitters; });
    }
  }
  // Adopt even a subemitter with no draw of its own. The parent is already known, so a cycle
  // terminates at that known RID; the wait above links it before either restart is published.
  if (waits) materialize(rec.subemitter, RefKind::Particles);
  // Restart only after the dependency graph is installed. Reading emitting above keeps a
  // completed one-shot stopped, even though its last observed setter still said true.
  if (server != nullptr && rec.emitting) ptrcall(kRsParticlesRestart, server, args, nullptr);
  pta_stat([t0](EmitterAdoptStats &s) { s.adopt_ns += now_ns() - t0; });
}
}  // namespace rs_adopt_impl

void adopt_emitters_reset() {
  std::lock_guard<std::mutex> lock(g_pta_mutex);
  g_pta_stats = EmitterAdoptStats();
  g_pta_sub_wait.clear();  // LAR6: the refusals are the refused map's (adopt_resources_begin)
}

void adopt_emitters_forget(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(g_pta_mutex);
  g_pta_sub_wait.erase(rid);  // LAR6: the refusal goes with adopt_resource_freed's erase
}

// LATE-RES (gap #5): an emitter whose process material is `unknown-material` (a pre-arm
// ParticleProcessMaterial a post-arm emitter was given). Adopt the material from the node (its
// getters, as adopt_ppm does) and re-link the emitter's process material (SetProcessMaterial now
// sees the adopted RID), so a builtin-driven receiver simulates the emitter. Defined here, after
// the PM7 helpers (pta_process_material, adopt_ppm) it uses.
void adopt_particles_resolve_unknown_material(
    const std::vector<Mirror::PpmUnknownMaterialCandidate> &candidates) {
  // pta_process_material reads through the PM7 binds, which only adopt_particles_ref resolved
  // before: a post-arm emitter given a pre-arm process material, with no pre-arm emitter adopted
  // yet, would otherwise call the engine through a null method bind.
  if (candidates.empty() || !pta_binds()) {
    return;
  }
  Mirror &m = mirror_instance();
  for (const Mirror::PpmUnknownMaterialCandidate &c : candidates) {
    void *node = node_of(c.item);
    if (node == nullptr || as(node, g_ppm.tag_gpu_particles) == nullptr) {
      continue;
    }
    const std::uint64_t rid = pta_process_material(node);
    if (rid == 0 || !m.knows_material(rid)) {
      continue;  // nothing adoptable: the emitter stays unknown-material
    }
    Mirror::ParticlesArgs a;
    a.rid = rid;
    m.particles_call(c.particles, Mirror::ParticlesOp::SetProcessMaterial, a, hooks_current_frame());
    std::lock_guard<std::mutex> lock(g_ppm_mutex);
    ++g_ppm_stats.unknown_material_keyed;
  }
}

}  // namespace rs
}  // namespace grc
