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

void Mirror::res_clear() {
  pub_textures_.clear();
  pub_meshes_.clear();
  pub_shaders_.clear();
  pub_materials_.clear();
  tex_share_.clear();
  mesh_share_.clear();
  shader_share_.clear();
  pub_payloads_.clear();
  payload_users_.clear();
  pub_dynamic_surfaces_ = 0;
  pub_dynamic_only_.clear();
  pub_serving_.clear();
  pub_names_.clear();
  inline_count_ = 0;
  inline_count_without_astc_ = 0;
  inline_count_variants_ = 0;
  keyed_bytes_ = 0;
  tex_jobbed_.clear();
  keyed_meshes_.clear();
  time_shaders_.clear();
  tex_tombstones_.clear();
  mesh_tombstones_.clear();
  tex_key_.clear();
  bad_meshes_.clear();
  tex_recheck_.clear();
  pending_ids_.clear();
  textures_.published_.clear();
  res_dynamic_readers_ = dynamic_hashes_read();
  textures_.mut_all();
  meshes_.mut_all();
  shaders_.mut_all();
  materials_.mut_all();
}

void Mirror::res_names_add(const ResName &name, int delta) {
  const auto *found = pub_names_.find_entry(name.hash);
  NameCount count = found != nullptr ? found->second : NameCount();
  const NameCount before = count;
  if (count.main == 0 && count.variant == 0) {
    count.payload_bytes = name.payload_bytes;
  }
  const auto adjust = [delta](std::uint32_t &slot) {
    slot = delta > 0 ? slot + 1 : slot - std::min<std::uint32_t>(slot, 1);
  };
  adjust(name.kind == NameKind::Variant ? count.variant : count.main);
  if (name.kind == NameKind::AstcProof) {
    adjust(count.astc_proof);
  }
  if (count.payload_bytes <= inline_max_) {
    inline_count_ += (count.main != 0) - (before.main != 0);
    inline_count_without_astc_ += (count.main > count.astc_proof) - (before.main > before.astc_proof);
    inline_count_variants_ += (count.main != 0 || count.variant != 0) -
                              (before.main != 0 || before.variant != 0);
  }
  if (count.main == 0 && count.variant == 0) {
    pub_names_.erase(name.hash);
  } else {
    pub_names_.set(name.hash, count);
  }
}

void Mirror::res_refresh_serving(const std::string &hash) {
  if (!serving_index_ || (pub_dynamic_surfaces_ == 0 && pub_dynamic_only_.empty())) {
    return;
  }
  const auto users = payload_users_.find(hash);
  const bool excluded = users != payload_users_.end() &&
                        users->second.dynamic == users->second.total &&
                        pub_names_.count(hash) == 0;
  if (excluded) {
    if (pub_dynamic_only_.count(hash) != 0) {
      return;
    }
    if (pub_dynamic_only_.empty()) {
      pub_serving_ = pub_payloads_;
    }
    pub_dynamic_only_.emplace(hash, true);
    pub_serving_.erase(hash);
  } else {
    pub_dynamic_only_.erase(hash);
    if (pub_dynamic_only_.empty()) {
      pub_serving_.clear();
      return;
    }
    const auto *body = pub_payloads_.find_entry(hash);
    if (body == nullptr) {
      pub_serving_.erase(hash);
    } else {
      const auto *served = pub_serving_.find_entry(hash);
      if (served == nullptr || served->second != body->second) {
        pub_serving_.set(hash, body->second);
      }
    }
  }
}

void Mirror::res_share_update(ResShare *old, ResShare now) {
  keyed_bytes_ = keyed_bytes_ - old->keyed_bytes + now.keyed_bytes;
  old->keyed_bytes = now.keyed_bytes;
  bool same_payloads = old->dynamic_mesh == now.dynamic_mesh &&
                       old->payloads.size() == now.payloads.size();
  for (std::size_t i = 0; same_payloads && i < now.payloads.size(); ++i) {
    same_payloads = old->payloads[i].first == now.payloads[i].first &&
                    old->payloads[i].second == now.payloads[i].second;
  }
  if (!same_payloads) {
    // Adds first, so a hash both lists hold never leaves the map. The newest bytes a hash is
    // published with are the ones the map holds (the same content, a fresh copy: the
    // spurious-texture-update sabotage's re-copy, say).
    for (const auto &entry : now.payloads) {
      PayloadUsers &users = payload_users_[entry.first];
      ++users.total;
      users.dynamic += now.dynamic_mesh;
      const PayloadMap::value_type *held = pub_payloads_.find_entry(entry.first);
      if (held == nullptr || held->second != entry.second) {
        pub_payloads_.set(entry.first, entry.second);
      }
    }
    for (const auto &entry : old->payloads) {
      const auto it = payload_users_.find(entry.first);
      it->second.dynamic -= old->dynamic_mesh;
      if (--it->second.total == 0) {
        payload_users_.erase(it);
        pub_payloads_.erase(entry.first);
      }
    }
    if (now.dynamic_mesh) {
      pub_dynamic_surfaces_ += now.payloads.size();
    }
    if (old->dynamic_mesh) {
      pub_dynamic_surfaces_ -= old->payloads.size();
    }
  }
  bool same_names = old->names.size() == now.names.size();
  for (std::size_t i = 0; same_names && i < now.names.size(); ++i) {
    same_names = old->names[i].hash == now.names[i].hash &&
                 old->names[i].kind == now.names[i].kind &&
                 old->names[i].payload_bytes == now.names[i].payload_bytes;
  }
  if (!same_names) {
    for (const ResName &name : now.names) {
      res_names_add(name, 1);
    }
    for (const ResName &name : old->names) {
      res_names_add(name, -1);
    }
    for (const ResName &name : now.names) {
      res_refresh_serving(name.hash);
    }
    for (const ResName &name : old->names) {
      res_refresh_serving(name.hash);
    }
    old->names = std::move(now.names);
  }
  if (!same_payloads) {
    for (const auto &entry : now.payloads) {
      res_refresh_serving(entry.first);
    }
    for (const auto &entry : old->payloads) {
      res_refresh_serving(entry.first);
    }
    old->payloads = std::move(now.payloads);
    old->dynamic_mesh = now.dynamic_mesh;
  }
}

void Mirror::res_publish_resources(
    const std::vector<std::uint32_t> &tex_visit_in,
    std::vector<std::pair<std::uint32_t, std::shared_ptr<TextureJob>>> *jobs) {
  const auto share_of = [](std::unordered_map<std::uint32_t, ResShare> *shares,
                           std::uint32_t id) -> ResShare * {
    return &(*shares)[id];
  };
  const auto drop_share = [this](std::unordered_map<std::uint32_t, ResShare> *shares,
                                 std::uint32_t id) {
    const auto it = shares->find(id);
    if (it != shares->end()) {
      res_share_update(&it->second, ResShare());
      shares->erase(it);
    }
  };
  const auto name_adder = [](ResShare *share) {
    return [share](const std::string &hash, std::uint64_t bytes, NameKind kind) {
      share->names.push_back(ResName{hash, bytes, kind});
    };
  };

  // Textures: the ones visited before publish_items, and those erased or marked since.
  bool more_all = false;
  std::vector<std::uint32_t> tex_visit = textures_.take(&more_all);
  tex_visit.insert(tex_visit.end(), tex_visit_in.begin(), tex_visit_in.end());
  std::sort(tex_visit.begin(), tex_visit.end());
  tex_visit.erase(std::unique(tex_visit.begin(), tex_visit.end()), tex_visit.end());
  ResMap<Texture>::Map &tex_map = textures_.unmarked();
  tex_jobbed_.clear();  // every jobbed texture is in tex_visit
  for (std::uint32_t id : tex_visit) {
    const auto it = tex_map.find(id);
    if (it == tex_map.end()) {
      if (pub_textures_.erase(id)) {
        ++stats_.hc_resources_republished;
      }
      drop_share(&tex_share_, id);
      pending_ids_.erase(id);
      tex_tombstones_.erase(id);
      continue;
    }
    ++stats_.hc_resources_visited;
    Texture &texture = it->second;
    settle(&texture);  // G8kw: a finished worker's hash and bytes, before they are published
    announce_astc(texture);  // a copy that finished since snapshot()'s own pass publishes its hash here
    ResShare share;
    TextureEntry entry;
    if (pending_ids_.count(id) != 0) {
      // G8kf: not ready, and never published as ok: carry it as `delivery-pending` (the shape the
      // hook already knows, no hash, no payload) and do not hold the snapshot back for it.
      Texture shown = texture;
      shown.status = TextureStatus::Unsupported;
      shown.has_reason = true;
      shown.reason = TextureReason::DeliveryPending;
      entry = wire_entry(shown, canvas2d_);
      if (texture.pending_version != texture.version) {
        ++pending_published_;  // textures, not snapshots
      }
      texture.pending_version = texture.version;
    } else {
      if (texture.kind == TextureKind::Image && texture.status == TextureStatus::Ok &&
          texture.job == nullptr) {
        texture.published_ok = true;
      }
      entry = wire_entry(texture, canvas2d_);
      if (texture.kind == TextureKind::Image && texture.status == TextureStatus::Ok &&
          texture.bytes != nullptr) {
        share.payloads.emplace_back(texture.copy.hash, texture.bytes);
        // G8kp: every variant the entry lists travels in the same content-addressed map (store,
        // HTTP), never as an inline record (rs_captured.h variant_refs).
        variant_bodies_of(entry, texture.copy, texture.generated, [&](const auto &hash, const auto &body) {
                            share.payloads.emplace_back(hash, body);
                          });
      } else if (texture.job != nullptr && texture.kind == TextureKind::Image &&
                 texture.status == TextureStatus::Ok) {
        jobs->emplace_back(id, texture.job);
      }
    }
    texture_entry_names(entry, name_adder(&share));
    const TextureEntry *old = pub_textures_.find(id);
    if (old == nullptr || texture_entry_difference(*old, entry) != nullptr) {
      pub_textures_.set(std::move(entry));
      ++stats_.hc_resources_republished;
    }
    res_share_update(share_of(&tex_share_, id), std::move(share));
    if (texture.status == TextureStatus::Freed) {
      tex_tombstones_.insert(id);
    } else {
      tex_tombstones_.erase(id);
    }
    if (texture.job != nullptr || texture.pending_version != 0) {
      tex_jobbed_.insert(id);
    }
    if (textures_.skip_dirty_) {
      textures_.published_.insert(id);
    }
  }

  // Meshes (G5e): each `ok` mesh's surfaces join the payload map under their wire hash (HC3). A
  // keyed surface changes key with every content, so it stays out and only its bytes are summed.
  bool all = false;
  ResMap<Mesh>::Map &mesh_map = meshes_.unmarked();
  for (std::uint32_t id : meshes_.take(&all)) {
    const auto it = mesh_map.find(id);
    if (it == mesh_map.end()) {
      if (pub_meshes_.erase(id)) {
        ++stats_.hc_resources_republished;
      }
      drop_share(&mesh_share_, id);
      keyed_meshes_.erase(id);
      continue;
    }
    ++stats_.hc_resources_visited;
    classify_mesh(&it->second);  // W11b: no-op unless V11Options.enabled
    ResShare share;
    MeshEntry entry = wire_mesh(&it->second, &share.payloads);
    bool keyed = false;
    for (const MeshSurface &surface : entry.surfaces) {
      if (surface.hash_is_key) {
        keyed = true;
        share.keyed_bytes += surface.payload_bytes;
      }
    }
    if (keyed) {
      keyed_meshes_.insert(id);
    } else {
      keyed_meshes_.erase(id);
    }
    share.dynamic_mesh = entry.dynamic;
    mesh_entry_names(entry, name_adder(&share));
    const MeshEntry *old = pub_meshes_.find(id);
    if (old == nullptr || mesh_entry_difference(*old, entry) != nullptr) {
      pub_meshes_.set(std::move(entry));
      ++stats_.hc_resources_republished;
    }
    res_share_update(share_of(&mesh_share_, id), std::move(share));
  }

  // G55d: shaders; the payload of every `ok` shader whose code travels (`source: "payload"`:
  // never a withheld one, D4) -- exactly payload_refs' set.
  ResMap<Shader>::Map &shader_map = shaders_.unmarked();
  for (std::uint32_t id : shaders_.take(&all)) {
    const auto it = shader_map.find(id);
    if (it == shader_map.end()) {
      if (pub_shaders_.erase(id)) {
        ++stats_.hc_resources_republished;
      }
      drop_share(&shader_share_, id);
      time_shaders_.erase(id);
      continue;
    }
    ++stats_.hc_resources_visited;
    const Shader &shader = it->second;
    ShaderEntry wire = wire_shader(shader);
    if (wire.status == ShaderStatus::Ok &&
        std::find(wire.uses.begin(), wire.uses.end(), ShaderUse::Time) != wire.uses.end()) {
      time_shaders_.insert(id);
    } else {
      time_shaders_.erase(id);
    }
    ResShare share;
    if (wire.status == ShaderStatus::Ok && wire.has_source &&
        wire.source == ShaderSource::Payload && wire.has_hash && shader.bytes != nullptr) {
      share.payloads.emplace_back(wire.hash, shader.bytes);
    }
    shader_entry_names(wire, name_adder(&share));
    const ShaderEntry *old = pub_shaders_.find(id);
    if (old == nullptr || shader_entry_difference(*old, wire) != nullptr) {
      pub_shaders_.set(std::move(wire));
      ++stats_.hc_resources_republished;
    }
    res_share_update(share_of(&shader_share_, id), std::move(share));
  }

  ResMap<Material>::Map &material_map = materials_.unmarked();
  for (std::uint32_t id : materials_.take(&all)) {
    const auto it = material_map.find(id);
    if (it == material_map.end()) {
      if (pub_materials_.erase(id)) {
        ++stats_.hc_resources_republished;
      }
      continue;
    }
    ++stats_.hc_resources_visited;
    MaterialEntry entry = wire_material(it->second);
    const MaterialEntry *old = pub_materials_.find(id);
    if (old == nullptr || material_entry_difference(*old, entry) != nullptr) {
      pub_materials_.set(std::move(entry));
      ++stats_.hc_resources_republished;
    }
  }
  stats_.hc_dirty_marks_dropped_textures = textures_.dropped_;
}

Captured Mirror::snapshot(std::uint64_t seq, std::uint64_t frame, bool retain_once_pending,
                          bool private_once, OnceIds *once_ids) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto unsupported_before = session_unsupported_.size();
  std::shared_ptr<OnceIncomplete> incomplete;
  if (private_once) incomplete = std::make_shared<OnceIncomplete>();
  Captured captured;
  Snapshot &out = captured.state;
  // the capture speaks render-stream/5; the stamp makes make_full /
  // make_patch carry the shader and material tables, the item material fields, the canvas
  // modulate and param_f64 (memory rs-g5d-rs4-switch-facts: Session V5 alone is not enough), on
  // top of /4's mesh table and cmd_i32 / mesh_f32 blocks.
  // render-stream/6 -- canvases carry layer/sublayer and the /6
  // session-level reasons; every table above is /5's.
  out.version = ProtocolVersion::V24;
  out.seq = seq;
  out.frame = frame;
  out.failures = failures_;
  out.default_texture_filter = default_filter_;
  out.default_texture_repeat = default_repeat_;
  if (canvas2d_) {
    out.root_view = root_view_locked();
    // Before anything below reads a shader's status.
    publish_globals();
    out.globals = pub_globals_;
  }

  // the resource tables are published state too.
  // A snapshot after reset() or after a setting the entries depend on rebuilds them; a change of
  // dynamic_hashes_read() rebuilds the mesh entries (their surface hashes or keys).
  if (!pub_valid_) {
    res_clear();
  }
  if (dynamic_hashes_read() != res_dynamic_readers_) {
    res_dynamic_readers_ = dynamic_hashes_read();
    meshes_.mut_all();
  }
  // A material's unsupported verdict reads the material, its shader and textures (and the
  // pending set, which moves only with a visited texture): every verdict is recomputed when a
  // texture or shader moved, only the moved materials' when only materials did (publish_items).
  hc_verdict_inputs_moved_ = textures_.all_dirty_ || !textures_.dirty_.empty() ||
                             !textures_.gone_.empty() || !tex_jobbed_.empty() ||
                             !tex_recheck_.empty() || shaders_.all_dirty_ ||
                             !shaders_.dirty_.empty() || !shaders_.gone_.empty() ||
                             materials_.all_dirty_;
  // The textures to visit: the marked and erased ones, and every texture a worker or a pending
  // recovery still holds (tex_jobbed_: settled and recovered here, as the full walk did for
  // every texture).
  bool tex_all = false;
  std::vector<std::uint32_t> tex_visit = textures_.take(&tex_all);
  if (!tex_jobbed_.empty() || !tex_recheck_.empty()) {
    tex_visit.insert(tex_visit.end(), tex_jobbed_.begin(), tex_jobbed_.end());
    std::sort(tex_visit.begin(), tex_visit.end());
    tex_visit.erase(std::unique(tex_visit.begin(), tex_visit.end()), tex_visit.end());
  }
  // G8kf: the textures this snapshot carries as `delivery-pending` (see below). Decided first,
  // because an item naming one needs its derived unsupported-texture entry like any unsupported
  // texture (render-stream.md "Unsupported operations"). HC4b: only a texture with a
  // job can be pending, and those are all visited, so the set is kept and updated in place.
  std::set<std::uint32_t> &pending_ids = pending_ids_;
  ResMap<Texture>::Map &tex_map = textures_.unmarked();
  for (std::uint32_t id : tex_visit) {
    const auto it = tex_map.find(id);
    if (it == tex_map.end()) {
      pending_ids.erase(id);
      tex_tombstones_.erase(id);
      continue;
    }
    Texture &texture = it->second;
    settle(&texture);
    if (resolve_pending(&texture)) {
      ++epoch_;  // the version moved under a snapshot taken before service_pending ran
    }
    // A worker or another thread's hook may have changed the image after service_basis().
    announce_astc(texture);
    if (publish_pending_ && texture.job != nullptr && texture.kind == TextureKind::Image &&
        texture.status == TextureStatus::Ok && !texture.published_ok) {
      pending_ids.insert(id);
    } else {
      pending_ids.erase(id);
    }
    if (texture.status == TextureStatus::Freed) {
      tex_tombstones_.insert(id);
    } else {
      tex_tombstones_.erase(id);
    }
  }
  // canvas2d: a map is resolved against what this snapshot carries, pending textures included.
  const bool maps_missing = canvas2d_ && resolve_canvas_maps(&tex_visit);
  // The inputs other items' derived entries read (publish_items step 3): a texture's own
  // unsupported-or-pending bit and its diffuse link, and a mesh's unsupported status, compared for
  // what moved (and for the textures the previous snapshot erased).
  hc_inputs_moved_ = false;
  {
    const auto tex_key = [&](std::uint32_t id) -> std::uint64_t {
      const Texture *t = textures_.find(id);
      if (t == nullptr) {
        return 0;
      }
      std::uint64_t key =
          t->status == TextureStatus::Unsupported || pending_ids.count(id) != 0 ? 1 : 0;
      if (t->kind == TextureKind::Canvas && t->has_diffuse) {
        key |= (static_cast<std::uint64_t>(t->diffuse_id) + 1) << 1;
      }
      // VS2: an `ok` proxy's target is read through by the derived rule, like a diffuse link.
      if (t->kind == TextureKind::Proxy && t->status == TextureStatus::Ok && t->has_target) {
        key |= (static_cast<std::uint64_t>(t->target_id) + 1) << 1;
      }
      return key;
    };
    const auto check = [&](std::uint32_t id) {
      const std::uint64_t key = tex_key(id);
      const auto it = tex_key_.find(id);
      const std::uint64_t old = it != tex_key_.end() ? it->second : 0;
      if (key == old) {
        return;
      }
      hc_inputs_moved_ = true;
      if (key == 0) {
        tex_key_.erase(it);
      } else {
        tex_key_[id] = key;
      }
    };
    for (std::uint32_t id : tex_visit) {
      check(id);
    }
    for (std::uint32_t id : tex_recheck_) {
      check(id);
    }
    tex_recheck_.clear();
    const auto mesh_check = [&](std::uint32_t id) {
      const Mesh *m = meshes_.find(id);
      const bool bad = m != nullptr && m->status == MeshStatus::Unsupported;
      if (bad ? bad_meshes_.insert(id).second : bad_meshes_.erase(id) != 0) {
        hc_inputs_moved_ = true;
      }
      if (m != nullptr && m->status == MeshStatus::Freed) {
        mesh_tombstones_.insert(id);
      } else {
        mesh_tombstones_.erase(id);
      }
    };
    if (meshes_.all_dirty_) {
      for (const auto &entry : meshes_.all()) {
        mesh_check(entry.first);
      }
      for (auto it = bad_meshes_.begin(); it != bad_meshes_.end();) {
        if (meshes_.find(*it) == nullptr) {
          hc_inputs_moved_ = true;
          it = bad_meshes_.erase(it);
        } else {
          ++it;
        }
      }
    } else {
      for (std::uint32_t id : meshes_.dirty_) {
        mesh_check(id);
      }
      for (std::uint32_t id : meshes_.gone_) {
        mesh_check(id);
      }
    }
  }

  // Under Skip, every known item whose parent chain reaches an
  // unknown RID is left out of the published state -- its item entry, its item-level unsupported
  // entries and its draw-index groups. No published container lists one (a withheld item's parent
  // is unknown or withheld itself), so canvases and the remaining items need no filtering. The
  // texture table is not filtered: a tombstone a withheld command names stays, as under Strict.
  // HC4a: the items hung from an unknown RID are tracked per marked item, so the withheld walk
  // (every item's parent chain) runs only while one exists.
  if (!pub_valid_ || items_.all_dirty_) {
    unknown_parent_ids_.clear();
    for (const auto &entry : items_.all()) {
      if (entry.second.unknown_parent != 0) {
        unknown_parent_ids_.insert(entry.first);
      }
    }
  } else {
    for (std::uint32_t id : items_.dirty_) {
      const Item *item = items_.find(id);
      if (item != nullptr && item->unknown_parent != 0) {
        unknown_parent_ids_.insert(id);
      } else {
        unknown_parent_ids_.erase(id);
      }
    }
    for (std::uint32_t id : items_.gone_) {
      unknown_parent_ids_.erase(id);
    }
  }
  const std::set<std::uint32_t> withheld =
      unknown_parent_ids_.empty() ? std::set<std::uint32_t>() : withheld_ids();
  if (skip_unknown()) {
    UnknownItems &unknown = out.unknown_items;
    unknown.present = true;
    unknown.unknown_rids = unknown_rids_.size();
    unknown.withheld_items = withheld.size();
    for (std::uint32_t id : withheld) {
      unknown.withheld_commands += items_.find(id)->state.commands.size();
    }
    unknown.unknown_calls = stats_.unknown_calls;
  }

  // Session-level entries first: degenerate-host-size (observed at session
  // start, so it is always first), then the others in first-observed order (render-stream.md "Transaction record").
  if (degenerate_host_size_) {
    UnsupportedRef ref;
    ref.op = "root_viewport_size";
    ref.has_item = false;
    ref.reason = UnsupportedReason::DegenerateHostSize;
    out.unsupported.push_back(std::move(ref));
  }
  // The session header fixes snap-2d for the stream; under canvas2d the root view's flags do.
  // List it right after degenerate-host-size. Name the transforms setter when that flag is set,
  // otherwise the vertices setter.
  const bool snap_transforms = canvas2d_ ? out.root_view->snap_2d_transforms : snap_transforms_;
  const bool snap_vertices = canvas2d_ ? out.root_view->snap_2d_vertices : snap_vertices_;
  if (snap_transforms || snap_vertices) {
    UnsupportedRef ref;
    ref.op = snap_transforms ? "viewport_set_snap_2d_transforms_to_pixel"
                             : "viewport_set_snap_2d_vertices_to_pixel";
    ref.has_item = false;
    ref.reason = UnsupportedReason::Snap2d;
    out.unsupported.push_back(std::move(ref));
  }
  if (maps_missing) {
    UnsupportedRef ref;
    ref.op = "canvas_texture_set_channel";
    ref.has_item = false;
    ref.reason = UnsupportedReason::CanvasTextureChannel;
    out.unsupported.push_back(std::move(ref));
  }
  if (canvas2d_ >= 3) publish_lights(out, retain_once_pending ? &captured : nullptr, incomplete.get());
  out.unsupported.insert(out.unsupported.end(), session_unsupported_.begin(),
                         session_unsupported_.end());
  // The two per-snapshot conditions follow the sticky entries: the global canvas transform
  // while it differs bitwise from the session reference, then a stacking tie between two
  // attached canvases (the renderer would order them by RID, rv.h:125-130).
  if (std::memcmp(global_current_.data(), global_reference_.data(),
                  sizeof(float) * global_current_.size()) != 0) {
    UnsupportedRef ref;
    ref.op = "viewport_set_global_canvas_transform";
    ref.has_item = false;
    ref.reason = UnsupportedReason::GlobalCanvasTransform;
    out.unsupported.push_back(std::move(ref));
  }
  {
    std::set<std::pair<std::int32_t, std::int32_t>> keys;
    bool tie = false;
    for (const auto &entry : canvases_) {
      const CanvasState &state = entry.second.state;
      if (!state.attached) {
        continue;
      }
      if (!keys.insert({state.layer, state.sublayer}).second) {
        tie = true;
        break;
      }
    }
    if (tie) {
      UnsupportedRef ref;
      ref.op = "viewport_set_canvas_stacking";
      ref.has_item = false;
      ref.reason = UnsupportedReason::CanvasStackingTie;
      out.unsupported.push_back(std::move(ref));
    }
  }

  // A tombstone leaves the table at the first snapshot in which nothing names it. The reference
  // counts (refs_) hold every name the rule reads: the items' commands and rid instance
  // parameters, a canvas texture's diffuse, a proxy's target, material rid parameters, shader
  // default textures, a multimesh's mesh, and an emitter's pass meshes and subemitter.
  const bool pt_on = pt_options_.enabled;
  // HC4a: the published items and canvases, the item-level entries and the items' references,
  // updated for what changed since the last snapshot (publish_items). The shadow oracle builds
  // them again by the full walk, here, where the walk always ran.
  ItemsPublished refs;
  publish_items(withheld, &refs);
  FullWalk walk;
  ItemsPublished walked_refs;  // the incremental references as of the walk (closed over below)
  if (hc_shadow_) {
    const std::set<std::uint32_t> withheld_full = withheld_ids();
    full_walk_items(withheld_full, &walk);
    walk.withheld_differs = withheld_full != withheld;
    walked_refs = refs;
  }
  std::set<std::uint32_t> &multimeshes_published = refs.multimeshes;
  std::set<std::uint32_t> &particles_published = refs.particles;
  if (!once_particles_.empty()) {
    for (const auto id : once_particles_) {
      if (particles_.count(id)) particles_published.insert(id);
    }
  }
  shadow_references();
  for (auto it = tex_tombstones_.begin(); it != tex_tombstones_.end();) {
    if (!refs_.textures.any(*it)) {
      textures_.erase(*it);
      tex_recheck_.push_back(*it);
      it = tex_tombstones_.erase(it);
    } else {
      ++it;
    }
  }
  // PM1: a multimesh's mesh keeps its tombstone (rule 6), and a multimesh tombstone leaves at the
  // first snapshot nothing names it, after its last state note.
  for (auto it = multimeshes_.begin(); it != multimeshes_.end();) {
    Multimesh &mm = it->second;
    note_multimesh(mm, frame);
    mm.noted_version = mm.version;
    if (mm.freed && !refs_.multimeshes.any(it->first)) {
      it = multimeshes_.erase(it);
      continue;
    }
    ++it;
  }
  // PM5: an emitter's draw pass meshes keep their tombstones; an emitter tombstone leaves at the
  // first snapshot nothing names it (no add_particles, no live emitter's subemitter), after its
  // last state note.
  if (pt_on) {
    for (auto it = particles_.begin(); it != particles_.end();) {
      Particles &pt = it->second;
      note_particles(pt, frame);
      pt.noted_version = pt.version;
      if (pt.freed && !refs_.particles.any(it->first) && !once_particles_.count(it->first)) {
        it = particles_.erase(it);
        continue;
      }
      ++it;
    }
  }
  // G5e: likewise a mesh tombstone leaves at the first snapshot no add_mesh names it.
  for (auto it = mesh_tombstones_.begin(); it != mesh_tombstones_.end();) {
    if (!refs_.meshes.any(*it)) {
      meshes_.erase(*it);
      it = mesh_tombstones_.erase(it);
    } else {
      ++it;
    }
  }
  // canvas-repeat holds only while a published item is refused its copies.
  for (std::size_t op = 0; op < repeat_refused_.size(); ++op) {
    if (repeat_refused_[op] == 0) continue;
    UnsupportedRef entry;
    entry.op = op == 0 ? "canvas_set_item_repeat" : "canvas_set_item_mirroring";
    entry.reason = UnsupportedReason::CanvasRepeat;
    out.unsupported.push_back(std::move(entry));
  }
  out.unsupported.insert(out.unsupported.end(), item_level_.begin(), item_level_.end());
  out.canvases = pub_canvases_;
  out.items = pub_items_;
  if (canvas2d_ >= 2) publish_skeletons(out);
  if (viewports_live_) {
    // VS2 (render-stream.md "Non-root viewports"): every entry, by id (the codec assigns `f`).
    out.viewports.reserve(viewports_.size());
    for (const auto &entry : viewports_) {
      out.viewports.push_back(entry.second.entry);
    }
  }
  // HC4b: the resource tables, the payload map and the name index, updated for the entries that
  // moved (res_publish_resources); this snapshot shares the rest.
  std::vector<std::pair<std::uint32_t, std::shared_ptr<TextureJob>>> jobs;
  if (retain_once_pending) {
    if (canvas2d_ && !pending_ids.empty()) {
      for (const auto id : mapped_canvases_) {
        const auto &canvas = tex_map.at(id);
        OncePendingMap map;
        map.texture = id;
        if (!canvas.normal_id) map.normal = map_texture_id(canvas.normal_rid, true);
        if (!canvas.specular_id) map.specular = map_texture_id(canvas.specular_rid, true);
        if (map.normal || map.specular) captured.once_pending_maps.push_back(map);
      }
      std::sort(captured.once_pending_maps.begin(), captured.once_pending_maps.end(),
                [](const auto &a, const auto &b) { return a.texture < b.texture; });
    }
    for (const auto id : pending_ids) {
      const auto it = tex_map.find(id);
      if (it == tex_map.end() || !it->second.job) continue;
      Texture &texture = it->second;
      OncePendingTexture retained;
      retained.ready = wire_entry(texture, canvas2d_);
      ++retained.ready.version;  // resolve_pending() publishes the recovered texture at this version
      retained.pending.job = texture.job;
      for (const auto kind : kGeneratedKinds) {
        retained.pending.astc_eligible[kind] =
            texture.generated[kind].result == BasisResult::Pending &&
            astc_eligible(texture.copy, texture.updated, kind);
        if (retained.pending.astc_eligible[kind]) texture.astc_held.unite(live_basis_demand_);
      }
      captured.once_pending.push_back(std::move(retained));
    }
  }
  res_publish_resources(tex_visit, &jobs);
  out.textures = pub_textures_;
  out.meshes = pub_meshes_;
  out.shaders = pub_shaders_;
  out.materials = pub_materials_;
  for (auto &job : jobs) {
    // G8kw: still on a worker. The entry is complete but for its hash; the caller holds the
    // snapshot back until resolve_captured() can fill it (rs_texture_worker.h).
    PendingTexture pending;
    pending.index = out.textures.index_of(job.first);
    pending.job = std::move(job.second);
    Texture &texture = tex_map.at(job.first);
    for (const GeneratedKind kind : kGeneratedKinds) {
      pending.astc_eligible[kind] = texture.generated[kind].result == BasisResult::Pending &&
                                    astc_eligible(texture.copy, texture.updated, kind);
      if (pending.astc_eligible[kind]) texture.astc_held.unite(live_basis_demand_);
    }
    captured.pending.push_back(std::move(pending));
  }
  if (live_basis_only_) captured.generated_demand = live_basis_demand_;
  captured.payloads = pub_payloads_;
  captured.dynamic_only = pub_dynamic_only_;
  if (!captured.dynamic_only.empty()) {
    captured.serving_source = pub_payloads_;
    captured.serving_map = pub_serving_;
  }
  captured.keyed_surfaces = !keyed_meshes_.empty();
  captured.keyed_bytes = keyed_bytes_;
  captured.names = pub_names_;
  captured.names_valid = true;
  captured.names_inline_max = inline_max_;
  captured.inline_count = inline_count_;
  captured.inline_count_without_astc = inline_count_without_astc_;
  captured.inline_count_variants = inline_count_variants_;
  if (carry_shader_time_ && !time_shaders_.empty()) {
    out.shader_time = shader_time_;  // P3-TM
  }
  if (carry_shader_time_ && once_reads_time_) captured.once_shader_time = shader_time_;
  if (pt_on) {
    // PM5 ("Publication"): the emitters a published add_particles names, closed over the
    // subemitters of published entries; tombstones included.
    std::vector<std::uint32_t> work(particles_published.begin(), particles_published.end());
    while (!work.empty()) {
      const std::uint32_t id = work.back();
      work.pop_back();
      const auto it = particles_.find(id);
      if (it == particles_.end() || it->second.freed || it->second.unknown_sub) {
        continue;
      }
      const std::uint32_t sub = it->second.sub_id;
      if (sub != 0 && particles_published.insert(sub).second) {
        work.push_back(sub);
      }
    }
    // Sabotage freeze-send-positions (FRZ-P): from the frame on, the frozen seat's encoder emits
    // every ok emitter's current emission transform (its position) each frame, the per-frame
    // positions the freeze forbids. The emit is counted (version and `emits` move) so the wire
    // stays valid; it changes every transaction's bytes, so the wire-byte-identity check catches it.
    if (pt_options_.send_positions_frame != 0 && frame >= pt_options_.send_positions_frame) {
      for (std::uint32_t id : particles_published) {
        auto it = particles_.find(id);
        if (it == particles_.end() || it->second.freed || !it->second.mode_2d) {
          continue;
        }
        rs2::ParticleEmit e;
        e.particles = id;
        e.restarts = it->second.restarts - it->second.restarts_dropped;
        e.flags = 0;
        const std::shared_ptr<std::vector<float>> &fl = it->second.floats;
        if (fl != nullptr && fl->size() >= kParticlesBaseFloats) {
          // The emission transform (floats 16..27) is the emitter's position this frame.
          for (std::size_t k = 0; k < 12; ++k) {
            e.floats[k] = (*fl)[16 + k];
          }
        }
        e.floats[15] = 1.0f;  // colour alpha (an opaque particle), velocity/custom stay zero
        pending_emits_.push_back(std::move(e));
        ++it->second.emits;
        ++it->second.version;
      }
    }
    out.particles.reserve(particles_published.size());
    for (std::uint32_t id : particles_published) {
      const auto it = particles_.find(id);
      if (it != particles_.end()) {
        out.particles.push_back(wire_particles(it->second, false));
      }
    }
    // The emit log: this frame's emits become one chunk; the tail keeps the last 4,096 emits.
    if (!pending_emits_.empty()) {
      auto chunk = std::make_shared<rs2::EmitChunk>();
      chunk->frame = frame;
      chunk->emits.swap(pending_emits_);
      auto tail = std::make_shared<rs2::EmitTail>();
      if (emit_tail_ != nullptr) {
        *tail = *emit_tail_;
      }
      tail->push_back(chunk);
      std::size_t total = 0;
      for (const auto &c : *tail) {
        total += c->emits.size();
      }
      while (total > rs2::kParticleEmitTail && !tail->empty()) {
        const std::size_t first = tail->front()->emits.size();
        if (total - first >= rs2::kParticleEmitTail) {
          total -= first;
          tail->erase(tail->begin());
          continue;
        }
        // Trim the oldest chunk to exactly the tail's bound.
        auto trimmed = std::make_shared<rs2::EmitChunk>(*tail->front());
        const std::size_t drop = total - rs2::kParticleEmitTail;
        trimmed->emits.erase(trimmed->emits.begin(),
                             trimmed->emits.begin() + static_cast<long>(drop));
        tail->front() = trimmed;
        total -= drop;
      }
      emit_tail_ = tail;
    }
    out.emit_tail = emit_tail_;
  }
  // PM1 (rule 9): the multimeshes a published add_multimesh names, tombstones included.
  out.multimeshes.reserve(multimeshes_published.size());
  for (std::uint32_t id : multimeshes_published) {
    const auto it = multimeshes_.find(id);
    if (it != multimeshes_.end()) {
      out.multimeshes.push_back(wire_multimesh(it->second));
    }
  }
  if (hc_shadow_) {
    full_walk_resources(&walk);
    shadow_compare(walk, walked_refs, &captured);
  }
  if (incomplete) {
    staged_recover_index_.for_each([&](const auto &entry) {
      if (staged_refused_.count(entry.first)) return;
      for (const auto &dep : entry.second) {
        switch (dep.kind) {
          case 0: {
            const auto *material = materials_.find(dep.owner);
            if (material && std::any_of(material->params.begin(), material->params.end(), [&](const auto &param) {
                  return !param.second.ok && param.second.unknown_tex_rid == entry.first;
                })) incomplete->materials.insert(dep.owner);
            break;
          }
          case 1: {
            const auto *item = items_.find(dep.owner);
            if (item && item->command_generation == dep.generation &&
                dep.command < item->state.commands.size() &&
                item->state.commands[dep.command].kind == CommandKind::Unsupported)
              incomplete->items.insert(dep.owner);
            break;
          }
          case 2: {
            const auto *shader = shaders_.find(dep.owner);
            if (shader && std::any_of(shader->unresolvable_defaults.begin(), shader->unresolvable_defaults.end(),
                    [&](const auto &param) { return param.second == entry.first; }))
              incomplete->shaders.insert(dep.owner);
            break;
          }
          case 3: {
            const auto *item = items_.find(dep.owner);
            if (item && std::any_of(item->instance_param_unsupported.begin(), item->instance_param_unsupported.end(),
                    [&](const auto &param) { return param.second == entry.first; }))
              incomplete->items.insert(dep.owner);
            break;
          }
          case 4: {
            const auto *proxy = textures_.find(dep.owner);
            if (proxy && proxy->version == dep.generation && proxy->status == TextureStatus::Unsupported)
              incomplete->textures.insert(dep.owner);
            break;
          }
          case 5: {
            const auto *canvas = textures_.find(dep.owner);
            if (canvas && canvas->pending_diffuse_rid == entry.first) incomplete->textures.insert(dep.owner);
            break;
          }
        }
      }
    });
    for (const auto id : mapped_canvases_) {
      const auto &canvas = tex_map.at(id);
      const auto waiting = [&](std::uint64_t rid) {
        return staged_recover_index_.count(rid) && !staged_refused_.count(rid);
      };
      if (waiting(canvas.normal_rid) || waiting(canvas.specular_rid)) incomplete->textures.insert(id);
    }
    captured.once_incomplete = std::move(incomplete);
    session_unsupported_.resize(unsupported_before);
  }
  if (once_ids) once_ids->reserve(*this);
  return captured;
}

bool Mirror::texture_source_body(std::uint64_t rid, int format, PayloadPtr *out) const {
  PayloadPtr body;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto id = texture_by_rid_.find(rid);
    if (id != texture_by_rid_.end()) {
      const auto *texture = textures_.find(id->second);
      if (texture != nullptr) {
        if (texture->job != nullptr && texture->job->done() && !texture->job->mispredict()) {
          const auto &actual = texture->job->actual();
          if (actual.format == format) body = texture->job->bytes();
          else if (image_format_from_name(actual.block_format) == format)
            body = actual.block_bytes;
        } else if (texture->copy.format == format && texture->bytes) body = texture->bytes;
        else if (image_format_from_name(texture->copy.block_format) == format)
          body = texture->copy.block_bytes;
      }
    }
  }
  *out = std::move(body);
  return bool(*out);
}

void Mirror::at_rest_census(RestCensus *out, std::unordered_set<const void *> *seen) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto &entry : textures_) {
    const Texture &texture = entry.second;
    out->add(texture.bytes, seen);
    out->add(texture.copy.block_bytes, seen);
    if (texture.job != nullptr && texture.job->done()) {
      out->add(texture.job->bytes(), seen);  // G8kw: finished, not settled
      out->add(texture.job->actual().block_bytes, seen);
    }
  }
}

void Mirror::set_recover(bool notes_on, bool republish, bool commands) {
  std::lock_guard<std::mutex> lock(mutex_);
  recover_commands_ = commands;
  recover_on_ = notes_on;
  recover_republish_ = republish;
}

void Mirror::texture_stage_pending(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid != 0 && recover_index_.count(rid) == 0) staged_recover_index_[rid];
}

void Mirror::texture_stage_finished(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = staged_recover_index_.find(rid);
  if (found == staged_recover_index_.end()) return;  // successful adoption already resolved it
  const auto dependents = found->second;
  const bool newly_refused = staged_refused_.insert(rid).second;
  if (newly_refused && canvas2d_ >= 3) ++epoch_;  // a waiting light can now report the refusal
  // It was genuinely unavailable. Preserve the original diagnostic contract: one note per
  // material or drawing item, bounded independently of the complete staged command list.
  for (const auto &dep : dependents)
    if (dep.kind == 0 || dep.kind == 1) note_recover_locked(rid, dep);
}

void Mirror::note_recover_locked(std::uint64_t rid, RecoverDependent dependent) {
  if (!recover_on_ || rid == 0) return;
  const auto pending = staged_recover_index_.find(rid);
  const bool staged = pending != staged_recover_index_.end() && staged_refused_.count(rid) == 0;
  if (!staged && pending != staged_recover_index_.end()) {
    const auto same = [&](const RecoverDependent &entry) {
      return entry.kind == dependent.kind && entry.owner == dependent.owner &&
             entry.command == dependent.command && entry.generation == dependent.generation;
    };
    if (std::none_of(pending->second.begin(), pending->second.end(), same))
      pending->second.push_back(dependent);
  }
  // Resource bindings and proxy wakes are scheduling dependencies, not refusal notes.
  if (!staged && dependent.kind > 1) return;
  auto &index = staged ? staged_recover_index_ : recover_index_;
  const auto found = index.find(rid);
  // Pending draws retain every command position; diagnostic notes deduplicate by owner.
  if (found != index.end() && !(staged && (dependent.kind == 1 || dependent.kind == 4))) {
    for (const auto &entry : found->second) {
      if (entry.kind == dependent.kind && entry.owner == dependent.owner) return;
    }
  }
  if (!staged && recover_entries_ >= kRecoverIndexMaxEntries) {
    ++recover_counts_.dropped;
    return;
  }
  index[rid].push_back(dependent);
  if (!staged) {
    ++recover_entries_;
    recover_peak_ = std::max(recover_peak_, recover_entries_);
  }
}

void Mirror::erase_recover_locked(std::uint64_t rid) {
  staged_recover_index_.erase(rid);
  staged_refused_.erase(rid);
  const auto found = recover_index_.find(rid);
  if (found == recover_index_.end()) return;
  recover_entries_ -= found->second.size();
  recover_index_.erase(found);
}

RecoverInfo Mirror::resolve_recover_locked(std::uint64_t rid, RecoverBy path) {
  RecoverInfo out;
  out.published_id = texture_by_rid_.find(rid)->second;
  const bool staged = recover_index_.count(rid) == 0;
  // Failed readbacks keep every command position beside their owner-deduplicated notes.
  auto &index = staged_recover_index_.count(rid) ? staged_recover_index_ : recover_index_;
  const auto found = index.find(rid);
  if (found == index.end()) return out;
  if (!staged && !recover_republish_) {
    out.republish_skipped = true;
    ++recover_counts_.republish_skipped_fault;
    return out;
  }
  for (const auto &dep : found->second) {
    if (dep.kind == 5) {
      Texture *canvas = textures_.mut(dep.owner);
      if (!canvas || canvas->kind != TextureKind::Canvas ||
          canvas->status != TextureStatus::Unsupported || !canvas->diffuse_unknown ||
          canvas->pending_diffuse_rid != rid) continue;
      canvas->has_diffuse = true;
      canvas->diffuse_id = out.published_id;
      count_refs(*canvas, true);  // an unknown diffuse named nothing
      canvas->diffuse_unknown = false;
      canvas->pending_diffuse_rid = 0;
      settle_canvas_status(canvas);
      ++canvas->version;
      note_proxy_use(out.published_id, 0);
      continue;
    }
    if (dep.kind == 4) {  // a proxy's queued base landed: wake the existing registry route
      Texture *proxy = recover_commands_ ? textures_.mut(dep.owner) : nullptr;
      if (!proxy || proxy->kind != TextureKind::Proxy || proxy->version != dep.generation ||
          proxy->status != TextureStatus::Unsupported) continue;
      proxy->route_tried = false;
      unresolved_untried_.insert(proxy->id);
      queue_existing_consumers(proxy->id);
      continue;
    }
    if (dep.kind == 2) {
      Shader *shader = recover_commands_ ? shaders_.mut(dep.owner) : nullptr;
      if (!shader) continue;
      const bool was_unresolved = !shader->unresolvable_defaults.empty();
      for (auto it = shader->unresolvable_defaults.begin(); it != shader->unresolvable_defaults.end();) {
        if (it->second != rid) { ++it; continue; }
        // unresolvable_defaults and default_textures never hold the same key.
        shader->default_textures[it->first] = out.published_id;
        refs_.textures.count(out.published_id, true);
        it = shader->unresolvable_defaults.erase(it);
        ++shader->version;
      }
      if (was_unresolved != !shader->unresolvable_defaults.empty()) {
        shader_defaults_changed(shader->id);
      }
      continue;
    }
    if (dep.kind == 3) {
      Item *item = recover_commands_ ? items_.mut(dep.owner) : nullptr;
      if (!item) continue;
      bool changed = false;
      for (auto it = item->instance_param_unsupported.begin(); it != item->instance_param_unsupported.end();) {
        if (it->second != rid) { ++it; continue; }
        // instance_param_unsupported and instance_params never hold the same name.
        Param &param = item->instance_params[it->first];
        param = {it->first, VariantType::Rid, 1, true, out.published_id, {}};
        count_refs(param, true);
        it = item->instance_param_unsupported.erase(it);
        changed = true;
      }
      if (changed) {
        item->state.instance_params.clear();
        for (const auto &entry : item->instance_params)
          item->state.instance_params.push_back(entry.second);
        note_proxy_use(out.published_id, item->rid);
      }
      continue;
    }
    if (dep.kind == 1) {
      if (!recover_commands_) continue;
      Item *item = items_.mut(dep.owner);
      if (!item || item->command_generation != dep.generation ||
          dep.command >= item->state.commands.size()) continue;
      Command command = item->state.commands[dep.command];
      if (command.kind != CommandKind::Unsupported ||
          command.unsupported_reason != UnsupportedCmdReason::UnknownTexture) continue;
      command.kind = dep.restore;
      command.name.clear();
      command.unsupported_reason = UnsupportedCmdReason::UnsupportedOp;
      command.has_tex = true;
      command.tex = out.published_id;
      if (command.kind == CommandKind::AddParticles) {
        const auto p = particles_.find(command.particles);
        if (p != particles_.end() && ppm_needs_locked(p->second))
          queue_ppm(p->first, item->rid);
      }
      count_refs(command, true);  // the `unsupported` one it replaces named nothing
      item->state.commands.replace(dep.command, std::move(command));
      ++item->state.content_version;
      note_proxy_use(out.published_id, item->rid);
      continue;
    }
    Material *material = materials_.mut(dep.owner);
    if (material == nullptr) continue;
    bool changed = false;
    for (auto &entry : material->params) {
      MaterialParam &param = entry.second;
      if (param.ok || param.reason != MaterialReason::UnknownTexture ||
          param.unknown_tex_rid != rid) continue;
      param.param = {entry.first, VariantType::Rid, 1, true, out.published_id, {}};
      param.ok = true;
      param.reason = MaterialReason::ParamType;
      param.unknown_tex_rid = 0;
      count_refs(param.param, true);  // a refused parameter named nothing
      changed = true;
      ++out.params;
      note_proxy_use(out.published_id, 0);  // VS2: an unresolved proxy gains a consumer
    }
    if (changed) {
      ++material->version;
      ++out.materials;
    }
  }
  if (!staged) {
    if (path == RecoverBy::Replace) ++recover_counts_.resolved_by_replace;
    else ++recover_counts_.resolved_by_adopt;
    recover_counts_.materials += out.materials;
    recover_counts_.params += out.params;
  }
  erase_recover_locked(rid);
  return out;
}

RefusalDependents Mirror::recover_dependents_locked(std::uint64_t rid, std::size_t cap) const {
  RefusalDependents out;
  cap = std::min(cap, kRefusalDependentsCap);
  const auto found = recover_index_.find(rid);
  if (found == recover_index_.end()) return out;
  for (const auto &entry : found->second) {
    if (entry.kind == 0) {
      const Material *material = materials_.find(entry.owner);
      if (material == nullptr) continue;
      RefusalDependents::Material dep;
      dep.id = entry.owner;
      for (const auto &param : material->params) {
        if (!param.second.ok && param.second.reason == MaterialReason::UnknownTexture &&
            param.second.unknown_tex_rid == rid) dep.params.push_back(param.first);
      }
      if (dep.params.empty()) continue;
      if (out.materials.size() < cap) out.materials.push_back(std::move(dep));
      else ++out.more;
    } else if (entry.kind == 1 || entry.kind == 3) {
      if (items_.find(entry.owner) == nullptr) continue;
      if (out.items.size() < cap) out.items.push_back({entry.owner, entry.op});
      else ++out.more;
    }
  }
  return out;
}

RefusalDependents Mirror::recover_dependents(std::uint64_t rid, std::size_t cap) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return recover_dependents_locked(rid, cap);
}

RecoverIndexReport Mirror::recover_report(std::size_t cap) const {
  std::lock_guard<std::mutex> lock(mutex_);
  RecoverIndexReport out = recover_counts_;
  out.entries = recover_entries_;
  out.peak = recover_peak_;
  cap = std::min(cap, kRecoverUnresolvedCap);
  recover_index_.for_each([&](const auto &entry) {
    if (out.unresolved.size() < cap) {
      out.unresolved.push_back({entry.first, false,
                               recover_dependents_locked(entry.first, kRefusalDependentsCap)});
    } else {
      ++out.unresolved_more;
    }
  });
  return out;
}

MirrorStats Mirror::stats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  MirrorStats out = stats_;
  out.recover_index = recover_entries_;
  out.live_canvases = canvases_.size();
  out.live_items = items_.size();
  out.live_textures = textures_.size();
  out.unknown_rids = unknown_rids_.size();
  out.withheld_items = withheld_ids().size();
  std::set<std::string> hashes;
  for (const auto &entry : textures_) {
    const Texture &texture = entry.second;
    if (texture.bytes != nullptr && hashes.insert(texture.copy.hash).second) {
      out.texture_payload_bytes += texture.bytes->held_bytes();
    } else if (texture.job != nullptr && texture.job->done() && texture.job->bytes() != nullptr &&
               hashes.insert(texture.job->actual().hash).second) {
      out.texture_payload_bytes += texture.job->bytes()->held_bytes();  // G8kw: finished, not settled
    }
  }
  for (const auto &entry : textures_) {
    if (entry.second.kind == TextureKind::Proxy &&
        entry.second.status == TextureStatus::Unsupported) {
      ++out.unresolved_now;  // VS2
    }
  }
  out.live_shaders = shaders_.size();
  out.live_materials = materials_.size();
  std::set<std::string> shader_hashes;
  for (const auto &entry : shaders_) {
    const Shader &shader = entry.second;
    if (shader.bytes != nullptr && shader_hashes.insert(shader.copy.hash).second) {
      out.shader_payload_bytes += shader.bytes->size();
    }
  }
  out.live_meshes = meshes_.size();
  out.live_multimeshes = multimeshes_.size();
  out.live_particles = particles_.size();
  std::set<std::string> mesh_hashes;
  std::set<const PayloadBytes *> mesh_unhashed;  // HC3: a surface not hashed (yet) counts by buffer
  for (const auto &entry : meshes_) {
    if (entry.second.dynamic) {
      ++out.meshes_dynamic;  // W11b
    }
    for (const MeshSurf &surface : entry.second.surfaces) {
      if (surface.bytes == nullptr) {
        continue;
      }
      if (surface.hash.empty() ? mesh_unhashed.insert(surface.bytes.get()).second
                               : mesh_hashes.insert(surface.hash).second) {
        out.mesh_payload_bytes += surface.bytes->size();
      }
    }
  }
  return out;
}

}  // namespace rs
}  // namespace grc
