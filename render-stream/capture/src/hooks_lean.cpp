#include "rs_dev_paths.h"
#include "rs_opacity.h"
#include "rs_hook_admission.h"
#include "rs_platform.h"
#include "hooks.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>

#include "abi.h"
#include "iface.h"
#include "report.h"
#include "rs_canvas_texture_shim.h"
#include "rs_mesh_payload.h"
#include "rs_mirror.h"
#include "rs_standby.h"
#include "rs_particles_shim.h"
#include "rs_skeleton_shim.h"
#include "rs_registry.h"
#include "rs_resource_log.h"
#include "rs_sha256.h"
#include "rs_shader_clock.h"
#include "rs_shader_payload.h"
#include "rs_texture_decode.h"
#include "rs_texture_cache.h"
#include "rs_texture_delivery.h"
#include "rs_texture_payload.h"
#include "rs_texture_release.h"
#include "rs_evict.h"
#include "rs_payload_rest.h"
#include "rs_texture_worker.h"
#include "rs_variant.h"

#include "hooks_internal.h"

namespace grc {

namespace {
//   1541: virtual void canvas_texture_set_channel(RID p_canvas_texture,
//                                                 CanvasTextureChannel p_channel, RID p_texture) = 0;
using FnCanvasTextureShading = void (*)(void *, RID, const Color *, float);

// --- hook table --------------------------------------------------------------

void hook_canvas_texture_set_shading_parameters(void *self, RID rid, const Color *color,
                                                  float shininess) {
  OffmainGuard inflight;
  bump(kCanvasTextureSetShadingParameters);
  original<FnCanvasTextureShading>(kCanvasTextureSetShadingParameters)(self, rid, color, shininess);
  if (rs::registry_on() && color)
    rs::registry_note_canvas_shading(rid.id, {color->r, color->g, color->b, color->a}, shininess);
  if (!g_canvas2d || color == nullptr || !(streaming() || log_active())) {
    return;  // only canvas2d carries the shading
  }
  const rs2::Color4 specular = {color->r, color->g, color->b, color->a};
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("canvas_texture_set_shading_parameters");
  if (streaming() && !omit) {
    mirror().canvas_texture_set_shading(rid.id, specular, shininess, current_frame());
  }
  resources().canvas_texture_set_shading(tap_context(), rid.id, specular, shininess, omit);
}

void hook_material_set_next_pass(void *self, RID rid, RID next) {
  bump(kMaterialSetNextPass);
  original<FnSetMaterial>(kMaterialSetNextPass)(self, rid, next);
  if (rs::registry_on()) rs::registry_note_material_next_pass(rid.id, next.id);
}

void hook_material_set_render_priority(void *self, RID rid, int priority) {
  bump(kMaterialSetRenderPriority);
  original<FnRidInt>(kMaterialSetRenderPriority)(self, rid, priority);
  if (rs::registry_on()) rs::registry_note_material_priority(rid.id, priority);
}

// Registry-only thunks. They never enter attachment-owned logs, mirrors, workers or adoption.
// These RIDs have no complete descriptor getter. Buffers, images, meshes and shader code are
// deliberately absent: a rendered host can read those back when it arms.

RID lean_canvas_texture_create(void *self) {
  bump(kCanvasTextureCreate);
  const RID result = original<FnCreate>(kCanvasTextureCreate)(self);
  registry_create(result.id, rs::RegistryKind::CanvasTexture);
  return result;
}

RID lean_multimesh_create(void *self) {
  bump(kMultimeshCreate);
  const RID result = original<FnCreate>(kMultimeshCreate)(self);
  registry_create(result.id, rs::RegistryKind::Multimesh);
  return result;
}

RID lean_skeleton_create(void *self) {
  bump(kSkeletonCreate);
  RID result = original<FnCreate>(kSkeletonCreate)(self);
  result.id = rs::skeleton_shim().on_create(result.id);
  return result;
}

RID lean_particles_create(void *self) {
  bump(kParticlesCreate);
  const RID result = original<FnCreate>(kParticlesCreate)(self);
  registry_create(result.id, rs::RegistryKind::Particles);
  if (rs::registry_on()) rs::registry_note_particles_restart_on_adopt(result.id);
  return result;
}

RID lean_material_create(void *self) {
  bump(kMaterialCreate);
  const RID result = original<FnCreate>(kMaterialCreate)(self);
  registry_create(result.id, rs::RegistryKind::Material);
  if (rs::registry_on()) rs::registry_note_material_readback(result.id);
  return result;
}

RID lean_material_create_from_shader(void *self, RID next, int32_t priority, RID shader) {
  bump(kMaterialCreateFromShader);
  const RID result = original<FnMaterialCreateFromShader>(kMaterialCreateFromShader)(self, next, priority, shader);
  registry_create(result.id, rs::RegistryKind::Material);
  if (rs::registry_on()) {
    rs::registry_note_material_shader(result.id, shader.id);
    rs::registry_note_material_next_pass(result.id, next.id);
    rs::registry_note_material_priority(result.id, priority);
    rs::registry_note_material_readback(result.id);
  }
  return result;
}

void lean_material_set_shader(void *self, RID material, RID shader) {
  bump(kMaterialSetShader);
  original<FnSetMaterial>(kMaterialSetShader)(self, material, shader);
  if (rs::registry_on()) rs::registry_note_material_shader(material.id, shader.id);
}

// Sampler arrays expose no length through RS getters. Keep only the load-time bindings;
// shader code and material values still come from the rendered server at attach.
void lean_shader_set_default_texture_parameter(void *self, RID shader, const void *name,
                                                RID texture, int32_t index) {
  bump(kShaderSetDefaultTextureParameter);
  original<FnShaderSetDefaultTextureParameter>(kShaderSetDefaultTextureParameter)(
      self, shader, name, texture, index);
  if (!rs::registry_on()) return;
  if (!rs::registry_lookup(shader.id, nullptr))
    registry_create(shader.id, rs::RegistryKind::Shader);
  rs::registry_note_shader_default_texture(shader.id, rs::decode_string_name(name), texture.id, index);
}

void lean_free(void *self, RID rid) {
  bump(kFree);
  if (rs::registry_on()) rs::registry_note_free(rid.id);
  if (g_canvas2d) {
    rs::drop_global_texture_proof(rid.id);
    rs::mirror_instance().forget_freed_rid(rid.id);  // the lean setters record too
  }
  original<FnFree>(kFree)(self, rid);
}

void lean_canvas_texture_set_channel(void *self, RID canvas_texture, int32_t channel,
                                     RID texture) {
  bump(kCanvasTextureSetChannel);
  original<FnCanvasTextureSetChannel>(kCanvasTextureSetChannel)(self, canvas_texture, channel,
                                                                texture);
  if (rs::registry_on()) rs::registry_note_canvas_channel(canvas_texture.id, channel, texture.id);
}

void lean_canvas_texture_set_shading_parameters(void *self, RID rid, const Color *color,
                                                float shininess) {
  bump(kCanvasTextureSetShadingParameters);
  original<FnCanvasTextureShading>(kCanvasTextureSetShadingParameters)(self, rid, color, shininess);
  if (rs::registry_on() && color)
    rs::registry_note_canvas_shading(rid.id, {color->r, color->g, color->b, color->a}, shininess);
}

void lean_canvas_texture_set_texture_filter(void *self, RID canvas_texture, int32_t filter) {
  bump(kCanvasTextureSetTextureFilter);
  original<FnRidEnum>(kCanvasTextureSetTextureFilter)(self, canvas_texture, filter);
  if (rs::registry_on()) rs::registry_note_canvas_filter(canvas_texture.id, filter);
}

void lean_canvas_texture_set_texture_repeat(void *self, RID canvas_texture, int32_t repeat) {
  bump(kCanvasTextureSetTextureRepeat);
  original<FnRidEnum>(kCanvasTextureSetTextureRepeat)(self, canvas_texture, repeat);
  if (rs::registry_on()) rs::registry_note_canvas_repeat(canvas_texture.id, repeat);
}

void lean_multimesh_allocate_data(void *self, RID multimesh, int instances, int32_t format,
                                  bool colors, bool custom, bool indirect) {
  bump(kMultimeshAllocateData);
  original<FnMultimeshAllocateData>(kMultimeshAllocateData)(self, multimesh, instances, format,
                                                            colors, custom, indirect);
  if (rs::registry_on()) rs::registry_note_multimesh_allocate(multimesh.id, instances, format, colors, custom, indirect);
}

void lean_multimesh_allocate_data_direct(void *self, RID multimesh, int instances, int32_t format,
                                  bool colors, bool custom) {
  bump(kMultimeshAllocateData);
  original<decltype(&lean_multimesh_allocate_data_direct)>(kMultimeshAllocateData)(
      self, multimesh, instances, format, colors, custom);
  if (rs::registry_on()) rs::registry_note_multimesh_allocate(multimesh.id, instances, format, colors, custom, false);
}

void lean_multimesh_set_mesh(void *self, RID multimesh, RID mesh) {
  bump(kMultimeshSetMesh);
  original<FnSetMaterial>(kMultimeshSetMesh)(self, multimesh, mesh);
  if (rs::registry_on()) rs::registry_note_multimesh_mesh(multimesh.id, mesh.id);
}

void lean_particles_set_mode(void *self, RID p, int32_t mode) {
  bump(kParticlesSetMode);
  original<FnRidEnum>(kParticlesSetMode)(self, p, mode);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Mode, mode, 0, nullptr, 0);
}

void lean_particles_set_emitting(void *self, RID p, bool enable) {
  bump(kParticlesSetEmitting);
  original<FnRidBool>(kParticlesSetEmitting)(self, p, enable);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Emitting, enable, 0, nullptr, 0);
}

void lean_particles_set_amount(void *self, RID p, int amount) {
  bump(kParticlesSetAmount);
  original<FnRidInt>(kParticlesSetAmount)(self, p, amount);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Amount, amount, 0, nullptr, 0);
}

void lean_particles_set_amount_ratio(void *self, RID p, float ratio) {
  bump(kParticlesSetAmountRatio);
  original<FnRidFloat>(kParticlesSetAmountRatio)(self, p, ratio);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(ratio);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetAmountRatio, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_lifetime(void *self, RID p, double lifetime) {
  bump(kParticlesSetLifetime);
  original<FnRidDouble>(kParticlesSetLifetime)(self, p, lifetime);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(lifetime);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetLifetime, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_one_shot(void *self, RID p, bool one_shot) {
  bump(kParticlesSetOneShot);
  original<FnRidBool>(kParticlesSetOneShot)(self, p, one_shot);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::OneShot, one_shot, 0, nullptr, 0);
}

void lean_particles_set_pre_process_time(void *self, RID p, double time) {
  bump(kParticlesSetPreProcessTime);
  original<FnRidDouble>(kParticlesSetPreProcessTime)(self, p, time);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(time);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetPreProcessTime, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_explosiveness_ratio(void *self, RID p, float ratio) {
  bump(kParticlesSetExplosivenessRatio);
  original<FnRidFloat>(kParticlesSetExplosivenessRatio)(self, p, ratio);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(ratio);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetExplosivenessRatio, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_randomness_ratio(void *self, RID p, float ratio) {
  bump(kParticlesSetRandomnessRatio);
  original<FnRidFloat>(kParticlesSetRandomnessRatio)(self, p, ratio);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(ratio);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetRandomnessRatio, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_custom_aabb(void *self, RID p, const AABB *aabb) {
  bump(kParticlesSetCustomAabb);
  original<FnMeshSetCustomAabb>(kParticlesSetCustomAabb)(self, p, aabb);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  if (aabb == nullptr) return;
  const float floats[] = {aabb->position.x, aabb->position.y, aabb->position.z,
                          aabb->size.x, aabb->size.y, aabb->size.z};
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetCustomAabb, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, floats, 6);
}

void lean_particles_set_speed_scale(void *self, RID p, double scale) {
  bump(kParticlesSetSpeedScale);
  original<FnRidDouble>(kParticlesSetSpeedScale)(self, p, scale);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(scale);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetSpeedScale, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_use_local_coordinates(void *self, RID p, bool enable) {
  bump(kParticlesSetUseLocalCoordinates);
  original<FnRidBool>(kParticlesSetUseLocalCoordinates)(self, p, enable);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Local, enable, 0, nullptr, 0);
}

void lean_particles_set_process_material(void *self, RID p, RID material) {
  bump(kParticlesSetProcessMaterial);
  original<FnSetMaterial>(kParticlesSetProcessMaterial)(self, p, material);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::ProcessMaterial, 0, material.id, nullptr, 0);
}

void lean_particles_set_fixed_fps(void *self, RID p, int fps) {
  bump(kParticlesSetFixedFps);
  original<FnRidInt>(kParticlesSetFixedFps)(self, p, fps);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::FixedFps, fps, 0, nullptr, 0);
}

void lean_particles_set_interpolate(void *self, RID p, bool enable) {
  bump(kParticlesSetInterpolate);
  original<FnRidBool>(kParticlesSetInterpolate)(self, p, enable);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Interpolate, enable, 0, nullptr, 0);
}

void lean_particles_set_fractional_delta(void *self, RID p, bool enable) {
  bump(kParticlesSetFractionalDelta);
  original<FnRidBool>(kParticlesSetFractionalDelta)(self, p, enable);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::FractionalDelta, enable, 0, nullptr, 0);
}

void lean_particles_set_collision_base_size(void *self, RID p, float size) {
  bump(kParticlesSetCollisionBaseSize);
  original<FnRidFloat>(kParticlesSetCollisionBaseSize)(self, p, size);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(size);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetCollisionBaseSize, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_seed(void *self, RID p, uint32_t seed) {
  bump(kParticlesSetSeed);
  original<FnRidU32>(kParticlesSetSeed)(self, p, seed);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Seed, seed, 0, nullptr, 0);
}

void lean_particles_set_transform_align(void *self, RID p, int32_t align) {
  bump(kParticlesSetTransformAlign);
  original<FnRidEnum>(kParticlesSetTransformAlign)(self, p, align);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::TransformAlign, align, 0, nullptr, 0);
}

void lean_particles_set_trails(void *self, RID p, bool enable, float length) {
  bump(kParticlesSetTrails);
  original<FnParticlesSetTrails>(kParticlesSetTrails)(self, p, enable, length);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Trails, enable, 0, &length, 1);
}

void lean_particles_set_trail_bind_poses(void *self, RID p, const Vector<Transform3D> *poses) {
  bump(kParticlesSetTrailBindPoses);
  original<FnParticlesSetTrailBindPoses>(kParticlesSetTrailBindPoses)(self, p, poses);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  std::vector<float> floats;
  for (int64_t i = 0, n = poses != nullptr ? poses->size() : 0; i < n; ++i) {
    const auto t = xform3_floats(poses->ptr()[i]);
    floats.insert(floats.end(), t.begin(), t.end());
  }
  rs::registry_note_particles(p.id, R::TrailBindPoses, 0, 0, floats.data(), floats.size());
}

void lean_particles_set_subemitter(void *self, RID p, RID sub) {
  bump(kParticlesSetSubemitter);
  original<FnSetMaterial>(kParticlesSetSubemitter)(self, p, sub);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Subemitter, 0, sub.id, nullptr, 0);
}

void lean_particles_set_draw_order(void *self, RID p, int32_t order_value) {
  bump(kParticlesSetDrawOrder);
  original<FnRidEnum>(kParticlesSetDrawOrder)(self, p, order_value);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::DrawOrder, order_value, 0, nullptr, 0);
}

void lean_particles_set_draw_passes(void *self, RID p, int count) {
  bump(kParticlesSetDrawPasses);
  original<FnRidInt>(kParticlesSetDrawPasses)(self, p, count);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::DrawPasses, count, 0, nullptr, 0);
}

void lean_particles_set_draw_pass_mesh(void *self, RID p, int pass, RID mesh) {
  bump(kParticlesSetDrawPassMesh);
  original<FnParticlesSetDrawPassMesh>(kParticlesSetDrawPassMesh)(self, p, pass, mesh);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::DrawPassMesh, pass, mesh.id, nullptr, 0);
}

void lean_particles_set_emission_transform(void *self, RID p, const Transform3D *transform) {
  bump(kParticlesSetEmissionTransform);
  original<FnParticlesSetTransform3d>(kParticlesSetEmissionTransform)(self, p, transform);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  if (transform == nullptr) return;
  const auto floats = xform3_floats(*transform);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetEmissionTransform, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, floats.data(), 12);
}

void lean_particles_set_emitter_velocity(void *self, RID p, const Vector3 *velocity) {
  bump(kParticlesSetEmitterVelocity);
  original<FnParticlesSetVector3>(kParticlesSetEmitterVelocity)(self, p, velocity);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  if (velocity == nullptr) return;
  const float floats[] = {velocity->x, velocity->y, velocity->z};
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetEmitterVelocity, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, floats, 3);
}

void lean_particles_set_interp_to_end(void *self, RID p, float interp) {
  bump(kParticlesSetInterpToEnd);
  original<FnRidFloat>(kParticlesSetInterpToEnd)(self, p, interp);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(interp);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetInterpToEnd, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

// A proxy's base binding has no renderer getter. Retain its identity and latest target while
// detached, including frame-rate updates from AnimatedTexture, without touching stream state.
RID lean_texture_proxy_create(void *self, RID base) {
  bump(kTextureProxyCreate);
  const uint64_t adjacent = take_adjacent_viewport(base.id);
  const RID result = original<FnRidToRid>(kTextureProxyCreate)(self, base);
  if (rs::registry_on() && rs::registry_viewports())
    rs::registry_note_proxy_create(result.id, base.id, adjacent);
  return result;
}

void lean_texture_proxy_update(void *self, RID proxy, RID base) {
  bump(kTextureProxyUpdate);
  const uint64_t adjacent = take_adjacent_viewport(base.id);
  original<FnSetMaterial>(kTextureProxyUpdate)(self, proxy, base);
  if (rs::registry_on() && rs::registry_viewports())
    rs::registry_note_proxy_update(proxy.id, base.id, adjacent);
}

// These lean thunks record only descriptors; no adoption, readback, mirror or payload work.
void lean_texture_set_size_override(void *self, RID texture, int width, int height) {
  bump(kTextureSetSizeOverride);
  if (rs::registry_on()) rs::registry_note_texture_size_override(texture.id, width, height);
  original<FnTextureSetSizeOverride>(kTextureSetSizeOverride)(self, texture, width, height);
}

void lean_texture_replace(void *self, RID texture, RID by_texture) {
  bump(kTextureReplace);
  if (rs::registry_on()) rs::registry_note_replace(texture.id, by_texture.id);
  if (g_canvas2d && texture.id != by_texture.id) {
    rs::drop_global_texture_proof(by_texture.id);
    rs::mirror_instance().forget_freed_rid(by_texture.id);
  }
  original<FnSetMaterial>(kTextureReplace)(self, texture, by_texture);
}

// canvas2d: the root view's setters cannot be read back from the server, so the lean table records
// them too.
void lean_viewport_set_canvas_cull_mask(void *self, RID viewport, uint32_t mask) {
  original<FnRidU32>(kViewportSetCanvasCullMask)(self, viewport, mask);
  rs::mirror_instance().note_viewport_cull_mask(viewport.id, mask);
}

void lean_viewport_set_snap_2d_transforms_to_pixel(void *self, RID viewport, bool enabled) {
  original<FnRidBool>(kViewportSetSnap2dTransformsToPixel)(self, viewport, enabled);
  rs::mirror_instance().note_viewport_snap_transforms(viewport.id, enabled);
}

void lean_viewport_set_snap_2d_vertices_to_pixel(void *self, RID viewport, bool enabled) {
  original<FnRidBool>(kViewportSetSnap2dVerticesToPixel)(self, viewport, enabled);
  rs::mirror_instance().note_viewport_snap_vertices(viewport.id, enabled);
}

// canvas2d: global shader parameters cannot be read back from the server either.
void lean_global_shader_parameter_add(void *self, const void *name, int32_t type,
                                      const void *value) {
  original<FnGlobalShaderAdd>(kGlobalShaderParameterAdd)(self, name, type, value);
  record_global_shader_call(rs::GlobalShaderCall::Add, name, type, value, false);
}

void lean_global_shader_parameter_remove(void *self, const void *name) {
  original<FnGlobalShaderRemove>(kGlobalShaderParameterRemove)(self, name);
  record_global_shader_call(rs::GlobalShaderCall::Remove, name, 0, nullptr, false);
}

void lean_global_shader_parameter_set(void *self, const void *name, const void *value) {
  original<FnGlobalShaderSet>(kGlobalShaderParameterSet)(self, name, value);
  record_global_shader_call(rs::GlobalShaderCall::Set, name, 0, value, false);
}

void lean_global_shader_parameter_set_override(void *self, const void *name, const void *value) {
  original<FnGlobalShaderSet>(kGlobalShaderParameterSetOverride)(self, name, value);
  record_global_shader_call(rs::GlobalShaderCall::SetOverride, name, 0, value, false);
}

template <HookId Id, auto Hook> struct LeanThunk;
template <HookId Id, typename R, typename... Args, R (*Hook)(Args...)>
struct LeanThunk<Id, Hook> {
  static R call(Args... args) {
    HookAdmission::Reader reader(g_lean_admission);
    if (!reader || internal_work())
      return original<R (*)(Args...)>(Id)(std::forward<Args>(args)...);
    g_hook_entries.fetch_add(1, std::memory_order_relaxed);
    return Hook(std::forward<Args>(args)...);
  }
};
}  // namespace

namespace hooks_impl {

void *lean_hook(HookId id) {
  switch (id) {
  case kViewportSetCanvasCullMask:
    return g_canvas2d ? as_ptr(&LeanThunk<kViewportSetCanvasCullMask, &lean_viewport_set_canvas_cull_mask>::call) : nullptr;
  case kViewportSetSnap2dTransformsToPixel:
    return g_canvas2d ? as_ptr(&LeanThunk<kViewportSetSnap2dTransformsToPixel, &lean_viewport_set_snap_2d_transforms_to_pixel>::call) : nullptr;
  case kViewportSetSnap2dVerticesToPixel:
    return g_canvas2d ? as_ptr(&LeanThunk<kViewportSetSnap2dVerticesToPixel, &lean_viewport_set_snap_2d_vertices_to_pixel>::call) : nullptr;
  case kSkeletonCreate:
    return as_ptr(&LeanThunk<kSkeletonCreate, &lean_skeleton_create>::call);
  case kGlobalShaderParameterAdd:
    return g_canvas2d ? as_ptr(&LeanThunk<kGlobalShaderParameterAdd, &lean_global_shader_parameter_add>::call) : nullptr;
  case kGlobalShaderParameterRemove:
    return g_canvas2d ? as_ptr(&LeanThunk<kGlobalShaderParameterRemove, &lean_global_shader_parameter_remove>::call) : nullptr;
  case kGlobalShaderParameterSet:
    return g_canvas2d ? as_ptr(&LeanThunk<kGlobalShaderParameterSet, &lean_global_shader_parameter_set>::call) : nullptr;
  case kGlobalShaderParameterSetOverride:
    return g_canvas2d ? as_ptr(&LeanThunk<kGlobalShaderParameterSetOverride, &lean_global_shader_parameter_set_override>::call) : nullptr;
  case kTextureSetSizeOverride: return as_ptr(&LeanThunk<kTextureSetSizeOverride, &lean_texture_set_size_override>::call);
  case kTextureReplace: return as_ptr(&LeanThunk<kTextureReplace, &lean_texture_replace>::call);
  case kTextureProxyCreate: return as_ptr(&LeanThunk<kTextureProxyCreate, &lean_texture_proxy_create>::call);
  case kTextureProxyUpdate: return as_ptr(&LeanThunk<kTextureProxyUpdate, &lean_texture_proxy_update>::call);
  case kCanvasTextureCreate: return as_ptr(&LeanThunk<kCanvasTextureCreate, &lean_canvas_texture_create>::call);
  case kMultimeshCreate: return as_ptr(&LeanThunk<kMultimeshCreate, &lean_multimesh_create>::call);
  case kParticlesCreate: return as_ptr(&LeanThunk<kParticlesCreate, &lean_particles_create>::call);
  case kMaterialCreate: return as_ptr(&LeanThunk<kMaterialCreate, &lean_material_create>::call);
  case kMaterialCreateFromShader: return as_ptr(&LeanThunk<kMaterialCreateFromShader, &lean_material_create_from_shader>::call);
  case kMaterialSetShader: return as_ptr(&LeanThunk<kMaterialSetShader, &lean_material_set_shader>::call);
  case kMaterialSetNextPass: return as_ptr(&LeanThunk<kMaterialSetNextPass, &hook_material_set_next_pass>::call);
  case kMaterialSetRenderPriority: return as_ptr(&LeanThunk<kMaterialSetRenderPriority, &hook_material_set_render_priority>::call);
  case kCanvasTextureSetShadingParameters: return as_ptr(&LeanThunk<kCanvasTextureSetShadingParameters, &lean_canvas_texture_set_shading_parameters>::call);
  case kShaderSetDefaultTextureParameter: return as_ptr(&LeanThunk<kShaderSetDefaultTextureParameter, &lean_shader_set_default_texture_parameter>::call);
  case kFree: return as_ptr(&LeanThunk<kFree, &lean_free>::call);
  case kCanvasTextureSetChannel: return as_ptr(&LeanThunk<kCanvasTextureSetChannel, &lean_canvas_texture_set_channel>::call);
  case kCanvasTextureSetTextureFilter: return as_ptr(&LeanThunk<kCanvasTextureSetTextureFilter, &lean_canvas_texture_set_texture_filter>::call);
  case kCanvasTextureSetTextureRepeat: return as_ptr(&LeanThunk<kCanvasTextureSetTextureRepeat, &lean_canvas_texture_set_texture_repeat>::call);
  case kMultimeshAllocateData:
    if (engine_profile().short_canvas_and_multimesh_calls)
      return as_ptr(&LeanThunk<kMultimeshAllocateData, &lean_multimesh_allocate_data_direct>::call);
    return as_ptr(&LeanThunk<kMultimeshAllocateData, &lean_multimesh_allocate_data>::call);
  case kMultimeshSetMesh: return as_ptr(&LeanThunk<kMultimeshSetMesh, &lean_multimesh_set_mesh>::call);
  case kParticlesSetMode: return as_ptr(&LeanThunk<kParticlesSetMode, &lean_particles_set_mode>::call);
  case kParticlesSetEmitting: return as_ptr(&LeanThunk<kParticlesSetEmitting, &lean_particles_set_emitting>::call);
  case kParticlesSetAmount: return as_ptr(&LeanThunk<kParticlesSetAmount, &lean_particles_set_amount>::call);
  case kParticlesSetAmountRatio: return as_ptr(&LeanThunk<kParticlesSetAmountRatio, &lean_particles_set_amount_ratio>::call);
  case kParticlesSetLifetime: return as_ptr(&LeanThunk<kParticlesSetLifetime, &lean_particles_set_lifetime>::call);
  case kParticlesSetOneShot: return as_ptr(&LeanThunk<kParticlesSetOneShot, &lean_particles_set_one_shot>::call);
  case kParticlesSetPreProcessTime: return as_ptr(&LeanThunk<kParticlesSetPreProcessTime, &lean_particles_set_pre_process_time>::call);
  case kParticlesSetExplosivenessRatio: return as_ptr(&LeanThunk<kParticlesSetExplosivenessRatio, &lean_particles_set_explosiveness_ratio>::call);
  case kParticlesSetRandomnessRatio: return as_ptr(&LeanThunk<kParticlesSetRandomnessRatio, &lean_particles_set_randomness_ratio>::call);
  case kParticlesSetCustomAabb: return as_ptr(&LeanThunk<kParticlesSetCustomAabb, &lean_particles_set_custom_aabb>::call);
  case kParticlesSetSpeedScale: return as_ptr(&LeanThunk<kParticlesSetSpeedScale, &lean_particles_set_speed_scale>::call);
  case kParticlesSetUseLocalCoordinates: return as_ptr(&LeanThunk<kParticlesSetUseLocalCoordinates, &lean_particles_set_use_local_coordinates>::call);
  case kParticlesSetProcessMaterial: return as_ptr(&LeanThunk<kParticlesSetProcessMaterial, &lean_particles_set_process_material>::call);
  case kParticlesSetFixedFps: return as_ptr(&LeanThunk<kParticlesSetFixedFps, &lean_particles_set_fixed_fps>::call);
  case kParticlesSetInterpolate: return as_ptr(&LeanThunk<kParticlesSetInterpolate, &lean_particles_set_interpolate>::call);
  case kParticlesSetFractionalDelta: return as_ptr(&LeanThunk<kParticlesSetFractionalDelta, &lean_particles_set_fractional_delta>::call);
  case kParticlesSetCollisionBaseSize: return as_ptr(&LeanThunk<kParticlesSetCollisionBaseSize, &lean_particles_set_collision_base_size>::call);
  case kParticlesSetSeed: return as_ptr(&LeanThunk<kParticlesSetSeed, &lean_particles_set_seed>::call);
  case kParticlesSetTransformAlign: return as_ptr(&LeanThunk<kParticlesSetTransformAlign, &lean_particles_set_transform_align>::call);
  case kParticlesSetTrails: return as_ptr(&LeanThunk<kParticlesSetTrails, &lean_particles_set_trails>::call);
  case kParticlesSetTrailBindPoses: return as_ptr(&LeanThunk<kParticlesSetTrailBindPoses, &lean_particles_set_trail_bind_poses>::call);
  case kParticlesSetSubemitter: return as_ptr(&LeanThunk<kParticlesSetSubemitter, &lean_particles_set_subemitter>::call);
  case kParticlesSetDrawOrder: return as_ptr(&LeanThunk<kParticlesSetDrawOrder, &lean_particles_set_draw_order>::call);
  case kParticlesSetDrawPasses: return as_ptr(&LeanThunk<kParticlesSetDrawPasses, &lean_particles_set_draw_passes>::call);
  case kParticlesSetDrawPassMesh: return as_ptr(&LeanThunk<kParticlesSetDrawPassMesh, &lean_particles_set_draw_pass_mesh>::call);
  case kParticlesSetEmissionTransform: return as_ptr(&LeanThunk<kParticlesSetEmissionTransform, &lean_particles_set_emission_transform>::call);
  case kParticlesSetEmitterVelocity: return as_ptr(&LeanThunk<kParticlesSetEmitterVelocity, &lean_particles_set_emitter_velocity>::call);
  case kParticlesSetInterpToEnd: return as_ptr(&LeanThunk<kParticlesSetInterpToEnd, &lean_particles_set_interp_to_end>::call);
  default: return nullptr;
  }
}

template <> void *thunk_ptr<kCanvasTextureSetShadingParameters>() { return as_ptr(&AttachmentThunk<kCanvasTextureSetShadingParameters, &hook_canvas_texture_set_shading_parameters>::call); }
template <> void *thunk_ptr<kMaterialSetNextPass>() { return as_ptr(&AttachmentThunk<kMaterialSetNextPass, &hook_material_set_next_pass>::call); }
template <> void *thunk_ptr<kMaterialSetRenderPriority>() { return as_ptr(&AttachmentThunk<kMaterialSetRenderPriority, &hook_material_set_render_priority>::call); }
}  // namespace hooks_impl

}  // namespace grc
