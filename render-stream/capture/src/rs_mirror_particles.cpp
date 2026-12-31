#include "rs_mirror.h"

#include "rs_command_digest.h"
#include "rs_flipbooks.h"
#include "rs_texture_delivery.h"
#include "rs_texture_release.h"
#include "rs_texture_worker.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <iterator>
#include <map>
#include <set>
#include <cstring>
#include <memory>
#include <utility>

#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_sha256.h"
#include "rs_shader_payload.h"
#include "rs_records.h"
#include "rs_texture_payload.h"
#include "rs_mirror_internal.h"

namespace grc {
namespace rs {

using namespace rs2;  // NOLINT: the wire types are the mirror's own types

// --- particles (PM5; render-stream.md "Particles") ------------------

namespace {

// GLES3's Particles struct defaults (drivers/gles3/storage/particles_storage.h): amount_ratio 1,
// lifetime 1, pre_process 0, explosiveness 0, randomness 0, speed_scale 1, collision_base_size
// 0.01, trail length 0, interp_to_end 0, request_process_time 0, custom AABB (-4,-4,-4, 8,8,8),
// emission transform identity, velocity 0.
std::shared_ptr<std::vector<float>> default_particle_floats() {
  return std::make_shared<std::vector<float>>(std::vector<float>{
      1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.01f, 0.0f, 0.0f, 0.0f,         // 0-9
      -4.0f, -4.0f, -4.0f, 8.0f, 8.0f, 8.0f,                               // 10-15
      1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f,  // 16-27
      0.0f, 0.0f, 0.0f});                                                   // 28-30
}

}  // namespace

Mirror::Particles *Mirror::find_particles(std::uint64_t rid) {
  if (rid == 0) {
    return nullptr;
  }
  const auto it = particles_by_rid_.find(rid);
  return it == particles_by_rid_.end() ? nullptr : &particles_.at(it->second);
}

bool Mirror::knows_particles(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return rid != 0 && particles_by_rid_.count(rid) != 0;
}

std::uint32_t Mirror::material_id_of(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = material_by_rid_.find(rid);
  return rid == 0 || it == material_by_rid_.end() ? 0 : it->second;
}

std::uint32_t Mirror::mesh_id_of(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = mesh_by_rid_.find(rid);
  return rid == 0 || it == mesh_by_rid_.end() ? 0 : it->second.id;
}

bool Mirror::particles_referenced(std::uint32_t id) const {
  shadow_references();
  return refs_.particles.any(id) || once_particles_.count(id) != 0;
}

void Mirror::retire_particles(Particles *p, std::uint64_t frame) {
  ParticlesCall ignored;
  particles_by_rid_.erase(p->rid);
  count_refs(*p, false);
  p->rid = 0;
  p->freed = true;
  p->floats.reset();
  p->material_rid = 0;
  p->material_id = 0;
  p->unknown_material = false;
  p->pass_rids.clear();
  p->pass_ids.clear();
  p->pass_unknown.clear();
  p->sub_rid = 0;
  p->sub_id = 0;
  p->unknown_sub = false;
  particles_moved(p, &ignored);
  if (!particles_referenced(p->id)) {
    note_particles(*p, frame);  // its last state, before the entry leaves for good
    particles_.erase(p->id);
  }
}

Mirror::ParticlesCall Mirror::particles_create(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  ParticlesCall out;
  if (!pt_options_.enabled || rid == 0) {
    return out;
  }
  if (omit_op_matches("particles_create", frame)) {
    ++stats_.dropped_omit_op;
    out.omitted = true;
    out.accepted = true;
    return out;
  }
  if (Particles *stale = find_particles(rid)) {
    retire_particles(stale, frame);  // a recycled RID value: the old id leaves
  }
  ++epoch_;
  Particles p;
  p.id = next_particles_id_++;
  p.rid = rid;
  p.floats = default_particle_floats();
  particles_by_rid_[rid] = p.id;
  out.known = true;
  out.accepted = true;
  out.changed = true;
  out.id = p.id;
  out.version = p.version;
  particles_.emplace(p.id, std::move(p));
  return out;
}

Mirror::ParticlesCall Mirror::particles_adopt(std::uint64_t rid, const ParticlesAdopt &a,
                                              std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  ParticlesCall out;
  if (!pt_options_.enabled || rid == 0 || particles_by_rid_.count(rid) != 0 ||
      a.floats.size() < kParticlesBaseFloats ||
      (a.floats.size() - kParticlesBaseFloats) % 12 != 0) {
    return out;
  }
  (void)frame;
  ++epoch_;
  Particles p;
  p.id = next_particles_id_++;
  p.rid = rid;
  p.adopted = true;
  p.mode_2d = a.mode_2d;
  p.emitting = a.emitting;
  p.amount = a.amount;
  p.one_shot = a.one_shot;
  p.fixed_fps = a.fixed_fps;
  p.interpolate = a.interpolate;
  p.fractional_delta = a.fractional_delta;
  p.local = a.local;
  p.draw_order = a.draw_order;
  p.transform_align = a.transform_align;
  p.trails = a.trails;
  p.seed = a.seed;
  p.restarts = 1;  // the constructor's restart: a joiner's emitter starts fresh (PM6a rule 4)
  if (a.material != 0) {
    const auto it = material_by_rid_.find(a.material);
    p.material_rid = a.material;
    p.material_id = it != material_by_rid_.end() ? it->second : 0;
    p.unknown_material = it == material_by_rid_.end();
  }
  for (std::uint64_t mesh : a.passes) {
    const auto it = mesh_by_rid_.find(mesh);
    p.pass_rids.push_back(mesh);
    p.pass_ids.push_back(mesh != 0 && it != mesh_by_rid_.end() ? it->second.id : 0);
    p.pass_unknown.push_back(mesh != 0 && it == mesh_by_rid_.end());
  }
  if (a.subemitter != 0) {
    const auto it = particles_by_rid_.find(a.subemitter);
    if (it != particles_by_rid_.end()) {
      p.sub_rid = a.subemitter;
      p.sub_id = it->second;
    }
  }
  p.floats = std::make_shared<std::vector<float>>(a.floats);
  particles_by_rid_[rid] = p.id;
  if (a.material != 0) {
    queue_ppm(p.id, 0);  // LAR4: its process material may need keying
  }
  out.known = true;
  out.accepted = true;
  out.changed = true;
  out.id = p.id;
  out.version = p.version;
  out.restarts = p.restarts;
  count_refs(p, true);
  particles_.emplace(p.id, std::move(p));
  return out;
}

bool Mirror::particles_float_slots(ParticlesOp op, std::size_t *at, std::size_t *count) {
  std::size_t a = 0;
  std::size_t n = 0;
  switch (op) {
    case ParticlesOp::SetAmountRatio: a = 0; n = 1; break;
    case ParticlesOp::SetLifetime: a = 1; n = 1; break;
    case ParticlesOp::SetPreProcessTime: a = 2; n = 1; break;
    case ParticlesOp::SetExplosivenessRatio: a = 3; n = 1; break;
    case ParticlesOp::SetRandomnessRatio: a = 4; n = 1; break;
    case ParticlesOp::SetSpeedScale: a = 5; n = 1; break;
    case ParticlesOp::SetCollisionBaseSize: a = 6; n = 1; break;
    case ParticlesOp::SetTrails: a = 7; n = 1; break;
    case ParticlesOp::SetInterpToEnd: a = 8; n = 1; break;
    case ParticlesOp::RequestProcessTime: a = 9; n = 1; break;
    case ParticlesOp::SetCustomAabb: a = 10; n = 6; break;
    case ParticlesOp::SetEmissionTransform: a = 16; n = 12; break;
    case ParticlesOp::SetEmitterVelocity: a = 28; n = 3; break;
    default: return false;
  }
  *at = a;
  *count = n;
  return true;
}

Mirror::ParticlesCall Mirror::particles_free(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  ParticlesCall out;
  if (!pt_options_.enabled) {
    return out;
  }
  Particles *p = find_particles(rid);
  if (p == nullptr) {
    ++stats_.particles_unknown;
    return out;
  }
  out.known = true;
  out.id = p->id;
  if (omit_op_matches("free", frame)) {
    ++stats_.dropped_omit_op;
    out.omitted = true;
    out.accepted = true;
    out.version = p->version;
    return out;
  }
  out.accepted = true;
  retire_particles(p, frame);
  out.changed = true;
  const auto it = particles_.find(out.id);
  out.version = it != particles_.end() ? it->second.version : 0;
  return out;
}

Mirror::ParticlesCall Mirror::particles_call(std::uint64_t rid, ParticlesOp op,
                                             const ParticlesArgs &args, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  ParticlesCall out;
  if (!pt_options_.enabled) {
    return out;
  }
  // RID arguments: their wire ids, for the hook log whether or not the call is accepted.
  if (op == ParticlesOp::SetProcessMaterial) {
    const auto it = material_by_rid_.find(args.rid);
    out.ref_id = args.rid != 0 && it != material_by_rid_.end() ? it->second : 0;
  } else if (op == ParticlesOp::SetDrawPassMesh) {
    const auto it = mesh_by_rid_.find(args.rid);
    out.ref_id = args.rid != 0 && it != mesh_by_rid_.end() ? it->second.id : 0;
  } else if (op == ParticlesOp::SetSubemitter) {
    const auto it = particles_by_rid_.find(args.rid);
    out.ref_id = args.rid != 0 && it != particles_by_rid_.end() ? it->second : 0;
  }
  Particles *p = find_particles(rid);
  if (p == nullptr) {
    ++stats_.particles_unknown;
    return out;
  }
  out.known = true;
  out.id = p->id;
  out.version = p->version;
  out.restarts = p->restarts;
  static const char *const kOpNames[] = {
      "particles_set_mode", "particles_set_emitting", "particles_set_amount",
      "particles_set_amount_ratio", "particles_set_lifetime", "particles_set_one_shot",
      "particles_set_pre_process_time", "particles_request_process_time",
      "particles_set_explosiveness_ratio", "particles_set_randomness_ratio",
      "particles_set_custom_aabb", "particles_set_speed_scale",
      "particles_set_use_local_coordinates", "particles_set_process_material",
      "particles_set_fixed_fps", "particles_set_interpolate", "particles_set_fractional_delta",
      "particles_set_collision_base_size", "particles_set_seed", "particles_set_transform_align",
      "particles_set_trails", "particles_set_trail_bind_poses", "particles_request_process",
      "particles_restart", "particles_set_subemitter", "particles_emit",
      "particles_set_draw_order", "particles_set_draw_passes", "particles_set_draw_pass_mesh",
      "particles_set_emission_transform", "particles_set_emitter_velocity",
      "particles_set_interp_to_end"};
  if (omit_op_matches(kOpNames[static_cast<int>(op)], frame)) {
    ++stats_.dropped_omit_op;
    out.omitted = true;
    out.accepted = true;
    return out;
  }
  // The float slots a setter writes (offset, count); count 0 for a non-float setter.
  std::size_t at = 0;
  std::size_t count = 0;
  bool changed = false;
  const auto set_bool = [&](bool *field) {
    const bool v = args.i != 0;
    changed = *field != v;
    *field = v;
  };
  const auto set_int = [&](std::int32_t *field) {
    const std::int32_t v = static_cast<std::int32_t>(args.i);
    changed = *field != v;
    *field = v;
  };
  out.accepted = true;
  switch (op) {
    case ParticlesOp::SetMode: {
      const bool v = args.i == 0;  // RS::PARTICLES_MODE_2D
      changed = p->mode_2d != v;
      p->mode_2d = v;
      break;
    }
    case ParticlesOp::SetEmitting: set_bool(&p->emitting); break;
    case ParticlesOp::SetAmount: set_int(&p->amount); break;
    case ParticlesOp::SetOneShot: set_bool(&p->one_shot); break;
    case ParticlesOp::SetUseLocalCoordinates: set_bool(&p->local); break;
    case ParticlesOp::SetFixedFps: set_int(&p->fixed_fps); break;
    case ParticlesOp::SetInterpolate: set_bool(&p->interpolate); break;
    case ParticlesOp::SetFractionalDelta: set_bool(&p->fractional_delta); break;
    case ParticlesOp::SetTransformAlign: set_int(&p->transform_align); break;
    case ParticlesOp::SetDrawOrder: set_int(&p->draw_order); break;
    case ParticlesOp::SetSeed: {
      const std::uint32_t v = static_cast<std::uint32_t>(args.i);
      changed = p->seed != v;
      p->seed = v;
      break;
    }
    case ParticlesOp::SetAmountRatio: at = 0; count = 1; break;
    case ParticlesOp::SetLifetime: at = 1; count = 1; break;
    case ParticlesOp::SetPreProcessTime: at = 2; count = 1; break;
    case ParticlesOp::SetExplosivenessRatio: at = 3; count = 1; break;
    case ParticlesOp::SetRandomnessRatio: at = 4; count = 1; break;
    case ParticlesOp::SetSpeedScale: at = 5; count = 1; break;
    case ParticlesOp::SetCollisionBaseSize: at = 6; count = 1; break;
    case ParticlesOp::SetInterpToEnd: at = 8; count = 1; break;
    case ParticlesOp::SetCustomAabb: at = 10; count = 6; break;
    case ParticlesOp::SetEmissionTransform: at = 16; count = 12; break;
    case ParticlesOp::SetEmitterVelocity: at = 28; count = 3; break;
    case ParticlesOp::RequestProcessTime:
      at = 9;
      count = 1;
      ++p->process_requests;
      changed = true;  // always: the counter moves
      break;
    case ParticlesOp::SetTrails: {
      const bool v = args.i != 0;
      changed = p->trails != v;
      p->trails = v;
      at = 7;
      count = 1;
      break;
    }
    case ParticlesOp::SetTrailBindPoses: {
      const std::size_t poses = args.f.size() / 12;
      std::vector<float> next(p->floats->begin(), p->floats->begin() + static_cast<long>(kParticlesBaseFloats));
      next.insert(next.end(), args.f.begin(), args.f.begin() + static_cast<long>(poses * 12));
      if (next.size() != p->floats->size() ||
          std::memcmp(next.data(), p->floats->data(), next.size() * sizeof(float)) != 0) {
        p->floats = std::make_shared<std::vector<float>>(std::move(next));
        changed = true;
      }
      break;
    }
    case ParticlesOp::RequestProcess:
      break;  // accepted; nothing the entry carries changes
    case ParticlesOp::Restart:
      if (pt_options_.drop_restart_frame != 0 && frame >= pt_options_.drop_restart_frame &&
          !drop_restart_done_) {
        // Sabotage drop-restart: counted in the host's state (the hook log), not on the wire.
        drop_restart_done_ = true;
        ++p->restarts_dropped;
        ++p->wire_version_skew;
      }
      if (pt_options_.drop_events_frame != 0 && frame >= pt_options_.drop_events_frame) {
        // Sabotage freeze-drop-events (FRZ-P): from the frame on, every restart is dropped on the
        // wire (the hook log keeps the true count), so the frozen seat's burst cannot be replayed.
        ++p->restarts_dropped;
        ++p->wire_version_skew;
      }
      ++p->restarts;
      changed = true;
      break;
    case ParticlesOp::Emit: {
      ++p->emits;
      changed = true;
      if (pt_options_.drop_events_frame != 0 && frame >= pt_options_.drop_events_frame) {
        // Sabotage freeze-drop-events: the emit never reaches the emit log (the wire), so the
        // frozen seat's emitted particles are missing from the replay.
        ++p->emits_dropped;
        ++p->wire_version_skew;
        out.restarts = p->restarts;
        break;
      }
      rs2::ParticleEmit e;
      e.particles = p->id;
      e.restarts = p->restarts - p->restarts_dropped;
      e.flags = args.flags;
      for (std::size_t k = 0; k < e.floats.size() && k < args.f.size(); ++k) {
        e.floats[k] = args.f[k];
      }
      pending_emits_.push_back(e);
      out.restarts = p->restarts;
      break;
    }
    case ParticlesOp::SetProcessMaterial: {
      const std::uint32_t id = out.ref_id;
      const bool unknown = args.rid != 0 && id == 0;
      changed = p->material_rid != args.rid || p->material_id != id || p->unknown_material != unknown;
      p->material_rid = args.rid;
      p->material_id = id;
      p->unknown_material = unknown;
      if (changed) {
        queue_ppm(p->id, 0);  // LAR4
      }
      break;
    }
    case ParticlesOp::SetSubemitter: {
      const std::uint32_t id = out.ref_id;
      const bool unknown = args.rid != 0 && id == 0;
      changed = p->sub_rid != args.rid || p->sub_id != id || p->unknown_sub != unknown;
      count_refs(*p, false);
      p->sub_rid = args.rid;
      p->sub_id = id;
      p->unknown_sub = unknown;
      count_refs(*p, true);
      break;
    }
    case ParticlesOp::SetDrawPasses: {
      if (args.i < 0) {
        out.accepted = false;  // Vector::resize refuses a negative size
        break;
      }
      const std::size_t n = static_cast<std::size_t>(args.i);
      changed = p->pass_rids.size() != n;
      count_refs(*p, false);
      p->pass_rids.resize(n, 0);
      p->pass_ids.resize(n, 0);
      p->pass_unknown.resize(n, false);
      count_refs(*p, true);
      break;
    }
    case ParticlesOp::SetDrawPassMesh: {
      if (args.i < 0 || static_cast<std::size_t>(args.i) >= p->pass_rids.size()) {
        out.accepted = false;  // ERR_FAIL_INDEX
        break;
      }
      const std::size_t k = static_cast<std::size_t>(args.i);
      const std::uint32_t id = out.ref_id;
      const bool unknown = args.rid != 0 && id == 0;
      changed = p->pass_rids[k] != args.rid || p->pass_ids[k] != id || p->pass_unknown[k] != unknown;
      count_refs(*p, false);
      p->pass_rids[k] = args.rid;
      p->pass_ids[k] = id;
      p->pass_unknown[k] = unknown;
      count_refs(*p, true);
      break;
    }
  }
  if (count != 0 && args.f.size() >= count) {
    float *dst = nullptr;
    if (std::memcmp(p->floats->data() + at, args.f.data(), count * sizeof(float)) != 0) {
      if (p->floats.use_count() > 1) {
        p->floats = std::make_shared<std::vector<float>>(*p->floats);  // a note still holds it
      } else {
        std::atomic_thread_fence(std::memory_order_acquire);  // HC5: see multimesh_writable
      }
      dst = p->floats->data() + at;
      std::memcpy(dst, args.f.data(), count * sizeof(float));
      changed = true;
    }
  }
  if (out.accepted && changed) {
    particles_moved(p, &out);
  }
  if (op == ParticlesOp::Emit) {
    out.restarts = p->restarts;
  }
  return out;
}

void Mirror::add_particles(std::uint64_t rid, std::uint64_t particles_rid, std::uint64_t texture,
                           std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_item_add_particles";
  Item *item = geometry_item(rid, kOp, frame);
  if (item == nullptr) {
    return;
  }
  Command command;
  const Particles *p = pt_options_.enabled ? find_particles(particles_rid) : nullptr;
  if (p == nullptr) {
    command.kind = CommandKind::Unsupported;
    command.name = kOp;
    command.unsupported_reason = pt_options_.enabled ? UnsupportedCmdReason::UnknownParticles
                                                     : UnsupportedCmdReason::UnsupportedOp;
  } else {
    command.kind = CommandKind::AddParticles;
    command.particles = p->id;
    geometry_texture(texture, kOp, *item, &command);
    // LAR4: a draw of an emitter that still needs work queues it with its drawing item.
    if (ppm_queue_on_ && ppm_needs_locked(*p)) {
      queue_ppm(p->id, rid);
    }
  }
  push_command(item, std::move(command), frame);
}

ParticlesEntry Mirror::wire_particles(const Particles &p, bool notes) const {
  ParticlesEntry out;
  out.id = p.id;
  out.origin = p.adopted ? Origin::Adopted : Origin::Created;
  out.version = notes ? p.version : p.version - p.wire_version_skew;
  out.mode_2d = p.mode_2d;
  out.emitting = p.emitting;
  out.amount = p.amount;
  out.one_shot = p.one_shot;
  out.fixed_fps = p.fixed_fps;
  out.interpolate = p.interpolate;
  out.fractional_delta = p.fractional_delta;
  out.local = p.local;
  out.draw_order = p.draw_order;
  out.transform_align = p.transform_align;
  out.trails = p.trails;
  out.seed = p.seed;
  out.restarts = notes ? p.restarts : p.restarts - p.restarts_dropped;
  out.emits = notes ? p.emits : p.emits - p.emits_dropped;
  out.process_requests = p.process_requests;
  if (p.freed) {
    out.status = ParticlesStatus::Freed;
    out.trail_poses = 0;
    return out;
  }
  out.floats = p.floats;
  out.trail_poses =
      p.floats != nullptr && p.floats->size() > kParticlesBaseFloats
          ? static_cast<std::uint32_t>((p.floats->size() - kParticlesBaseFloats) / 12)
          : 0;
  if (!p.trails && out.trail_poses > 0) {
    // particles-entry: trail poses need trails. GLES3 keeps bind poses set while trails are off
    // but never uses them, so the wire (and the hook log's state line) carries none until trails
    // turn on; the poses come back with them, because the mirror keeps them.
    out.floats = std::make_shared<const std::vector<float>>(
        p.floats->begin(), p.floats->begin() + kParticlesBaseFloats);
    out.trail_poses = 0;
  }
  out.process_material = p.unknown_material ? 0 : p.material_id;
  out.draw_passes.reserve(p.pass_ids.size());
  bool unknown_mesh = false;
  for (std::size_t k = 0; k < p.pass_ids.size(); ++k) {
    unknown_mesh = unknown_mesh || p.pass_unknown[k];
    out.draw_passes.push_back(p.pass_unknown[k] ? 0 : p.pass_ids[k]);
  }
  out.subemitter = p.unknown_sub ? 0 : p.sub_id;
  out.has_reason = true;
  if (!p.mode_2d) {
    out.reason = ParticlesReason::Particles3d;
  } else if (p.unknown_material) {
    out.reason = ParticlesReason::UnknownMaterial;
  } else if (unknown_mesh) {
    out.reason = ParticlesReason::UnknownMesh;
  } else if (p.unknown_sub) {
    out.reason = ParticlesReason::UnknownParticles;
  } else {
    out.has_reason = false;
  }
  out.status = out.has_reason ? ParticlesStatus::Unsupported : ParticlesStatus::Ok;
  return out;
}

void Mirror::note_particles(const Particles &p, std::uint64_t frame) {
  if (!pt_options_.state_notes || p.noted_version == p.version) {
    return;
  }
  ParticlesStateNote note;
  note.frame = frame;
  note.rid = p.rid;
  note.entry = wire_particles(p, true);
  particles_notes_.push_back(std::move(note));
}

std::vector<Mirror::ParticlesStateNote> Mirror::take_particles_states() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<ParticlesStateNote> out;
  out.swap(particles_notes_);
  return out;
}

void Mirror::queue_ppm(std::uint32_t particles, std::uint64_t item) {
  if (!ppm_queue_on_) {
    return;
  }
  ppm_queue_.emplace_back(particles, item);
  ppm_queued_.store(true, std::memory_order_release);
}

bool Mirror::ppm_needs_locked(const Particles &p) const {
  if (p.freed) {
    return false;
  }
  if (p.unknown_material) {
    return p.material_rid != 0;
  }
  if (p.material_id == 0) {
    return false;
  }
  const Material *material = materials_.find(p.material_id);
  if (material == nullptr) {
    return false;
  }
  if (material->shader_unknown) {
    return true;
  }
  if (!material->has_shader) {
    return false;
  }
  const Shader *shader = shaders_.find(material->shader);
  return shader != nullptr && !shader->has_ppm && !shader->particle_program &&
         shader->has_code && shader->copy.mode == "particles";
}

void Mirror::set_ppm_queue(bool on) {
  std::lock_guard<std::mutex> lock(mutex_);
  ppm_queue_on_ = on;
  if (!on) {
    ppm_queue_.clear();
    ppm_queue_materials_.clear();
    ppm_queued_.store(false, std::memory_order_release);
  }
}

std::uint64_t Mirror::ppm_scans() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return ppm_scans_;
}

Mirror::PpmResolveCandidates Mirror::take_ppm_candidates() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::pair<std::uint32_t, std::uint64_t>> queue;
  std::vector<std::uint32_t> materials;
  queue.swap(ppm_queue_);
  materials.swap(ppm_queue_materials_);
  ppm_queued_.store(false, std::memory_order_release);
  std::map<std::uint32_t, std::vector<std::uint64_t>> only;  // particles id -> drawing items
  for (const auto &q : queue) {
    std::vector<std::uint64_t> &items = only[q.first];
    if (q.second != 0 && std::find(items.begin(), items.end(), q.second) == items.end()) {
      items.push_back(q.second);
    }
  }
  if (!materials.empty()) {
    // A material's shader binding changed: every live emitter on it (the emitters, not the items).
    std::sort(materials.begin(), materials.end());
    for (const auto &entry : particles_) {
      if (!entry.second.freed && entry.second.material_id != 0 &&
          std::binary_search(materials.begin(), materials.end(), entry.second.material_id)) {
        only[entry.first];
      }
    }
  }
  if (only.empty()) {
    return PpmResolveCandidates();
  }
  return ppm_resolve_candidates_locked(&only, &ppm_scans_);
}

Mirror::PpmResolveCandidates Mirror::ppm_resolve_candidates_locked(
    const std::map<std::uint32_t, std::vector<std::uint64_t>> *only, std::uint64_t *scans) const {
  PpmResolveCandidates out;
  if (!pt_options_.enabled) {
    return out;
  }
  // What each emitter needs, from its own material and shader (no item walk): the
  // particle_process_material builtin of a keyable particles shader, a re-key of an unknown-shader
  // material (LATE-CMBT), or the adoption of an unknown material (LATE-RES).
  enum class Need { None, Builtin, UnknownShader, UnknownMaterial };
  std::vector<std::pair<const Particles *, Need>> needs;
  std::vector<const Particles *> live;
  if (only == nullptr) {
    for (const auto &entry : particles_) live.push_back(&entry.second);
  } else {
    for (const auto &entry : *only) {
      const auto it = particles_.find(entry.first);
      if (it != particles_.end()) live.push_back(&it->second);
    }
  }
  for (const Particles *pp : live) {
    const Particles &p = *pp;
    if (p.freed) {
      continue;
    }
    if (p.unknown_material) {
      if (p.material_rid != 0) needs.emplace_back(&p, Need::UnknownMaterial);
      continue;
    }
    if (p.material_id == 0) {
      continue;
    }
    const auto material = materials_.all().find(p.material_id);
    if (material == materials_.all().end()) {
      continue;
    }
    if (material->second.shader_unknown) {
      needs.emplace_back(&p, Need::UnknownShader);
    }
    if (!material->second.has_shader) {
      continue;
    }
    const auto shader = shaders_.all().find(material->second.shader);
    if (shader != shaders_.all().end() && !shader->second.has_ppm &&
        !shader->second.particle_program && shader->second.has_code &&
        shader->second.copy.mode == "particles") {
      needs.emplace_back(&p, Need::Builtin);
    }
  }
  if (needs.empty()) {
    return out;  // nothing to resolve: the items' commands are never walked
  }
  // The items drawing each emitter id: the queue's drawing items (each still drawing it), and one
  // walk of every item's commands for an emitter that came with none (every emitter when `only` is
  // null).
  std::map<std::uint32_t, std::vector<std::uint64_t>> drawn_by;
  bool walk = only == nullptr;
  if (only != nullptr) {
    for (const auto &need : needs) {
      const auto q = only->find(need.first->id);
      for (std::uint64_t rid : q->second) {
        const Item *item = peek_item(rid);
        if (item == nullptr) continue;
        for (const Command &command : item->state.commands) {
          if (command.kind == CommandKind::AddParticles && command.particles == need.first->id) {
            drawn_by[need.first->id].push_back(rid);
            break;
          }
        }
      }
      if (drawn_by.count(need.first->id) == 0) walk = true;
    }
  }
  if (walk) {
    if (scans != nullptr) ++*scans;
    std::set<std::uint32_t> missing;
    for (const auto &need : needs) {
      if (drawn_by.count(need.first->id) == 0) missing.insert(need.first->id);
    }
    for (const auto &entry : items_.all()) {
      for (const Command &command : entry.second.state.commands) {
        if (command.kind == CommandKind::AddParticles && missing.count(command.particles) != 0) {
          drawn_by[command.particles].push_back(entry.second.rid);
        }
      }
    }
  }
  std::map<std::uint32_t, std::size_t> index;  // shader id -> out.builtin index
  for (const auto &need : needs) {
    const Particles &p = *need.first;
    const auto items = drawn_by.find(p.id);
    if (items == drawn_by.end()) {
      continue;
    }
    switch (need.second) {
      case Need::Builtin: {
        const auto material = materials_.all().find(p.material_id);
        const auto shader = shaders_.all().find(material->second.shader);
        auto at = index.find(shader->first);
        if (at == index.end()) {
          at = index.emplace(shader->first, out.builtin.size()).first;
          PpmCandidate c;
          c.shader_rid = shader->second.rid;
          out.builtin.push_back(std::move(c));
        }
        for (std::uint64_t item : items->second) {
          out.builtin[at->second].pairs.emplace_back(p.material_rid, item);
        }
        break;
      }
      case Need::UnknownShader: {
        const auto material = materials_.all().find(p.material_id);
        for (std::uint64_t item : items->second) {
          out.unknown_shader.emplace_back(material->second.rid, item);
        }
        break;
      }
      case Need::UnknownMaterial:
        for (std::uint64_t item : items->second) {
          PpmUnknownMaterialCandidate c;
          c.particles = p.rid;
          c.material = p.material_rid;
          c.item = item;
          out.unknown_material.push_back(std::move(c));
        }
        break;
      case Need::None:
        break;
    }
  }
  return out;
}

Mirror::PpmResolveCandidates Mirror::ppm_resolve_candidates() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return ppm_resolve_candidates_locked(nullptr, nullptr);
}

std::vector<Mirror::PpmCandidate> Mirror::ppm_candidates() const {
  return ppm_resolve_candidates().builtin;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> Mirror::ppm_unknown_candidates() const {
  return ppm_resolve_candidates().unknown_shader;
}

std::vector<Mirror::PpmUnknownMaterialCandidate> Mirror::ppm_unknown_material_candidates() const {
  return ppm_resolve_candidates().unknown_material;
}

void Mirror::set_shader_particle_program(std::uint64_t shader_rid) {
  std::lock_guard<std::mutex> lock(mutex_);
  Shader *shader = find_shader(shader_rid);
  if (!pt_options_.enabled || shader == nullptr || shader->has_ppm || shader->particle_program ||
      !shader->has_code || shader->copy.mode != "particles") {
    return;
  }
  const auto before = shader_reason(*shader);
  shader->particle_program = true;
  if (shader_reason(*shader) != before) shader_verdict_changed(*shader);
}

void Mirror::set_shader_ppm(std::uint64_t shader_rid,
                            const rs2::BuiltinParticleProcessMaterial &key) {
  std::lock_guard<std::mutex> lock(mutex_);
  Shader *shader = find_shader(shader_rid);
  if (shader == nullptr || (shader->has_ppm && shader->ppm == key)) {
    return;
  }
  shader->has_ppm = true;
  shader->ppm = key;
  ++shader->version;
  ++stats_.ppm_resolved;
  ++epoch_;
}

}  // namespace rs
}  // namespace grc
