#include "rs_once_hold.h"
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

// --- viewport surfaces (VS2; render-stream.md "Non-root viewports") ----------

void Mirror::set_viewports(bool live) {
  std::lock_guard<std::mutex> lock(mutex_);
  viewports_live_ = live;
}

bool Mirror::viewports_live() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return viewports_live_;
}

int Mirror::handler_viewport(std::uint64_t viewport, const char *op, std::uint64_t frame,
                             ViewportRec **out) {
  if (viewport == root_viewport_rid_ && root_viewport_rid_ != 0) {
    return 0;
  }
  if (!viewports_live_) {
    session_unsupported(op, UnsupportedReason::NonRootViewport);  // exactly /15's typing
    return 2;
  }
  if (viewport == 0) {
    return 3;  // RID(): the engine refuses it and nothing changes
  }
  const auto it = viewport_by_rid_.find(viewport);
  if (it != viewport_by_rid_.end()) {
    *out = &viewports_.at(it->second);
    return 1;
  }
  ++stats_.unknown_viewport_calls;
  unknown(viewport, op, frame);
  return 3;
}

Mirror::ViewportRec *Mirror::viewport_for(std::uint64_t vp, const char *op, std::uint64_t frame) {
  if (vp == 0 || (vp == root_viewport_rid_ && root_viewport_rid_ != 0)) {
    return nullptr;  // RID() is refused by the engine; the root is the session's, not an entry
  }
  const auto it = viewport_by_rid_.find(vp);
  if (it != viewport_by_rid_.end()) {
    return &viewports_.at(it->second);
  }
  ++stats_.unknown_viewport_calls;
  unknown(vp, op, frame);
  return nullptr;
}

void Mirror::update_3d(ViewportRec *v) {
  // D9: a camera is attached, 3D is not disabled and the viewport's scenario holds an instance.
  bool world = v->adopt_world;
  if (!world && v->scenario != 0) {
    const auto it = scenario_instances_.find(v->scenario);
    world = it != scenario_instances_.end() && it->second != 0;
  }
  const bool now = (v->camera != 0 || v->adopt_camera) && !v->disable_3d && world;
  if (now) {
    if (!v->ever_3d) {
      v->ever_3d = true;
      ++stats_.renders_3d;
    }
    session_unsupported("viewport_attach_camera", UnsupportedReason::Viewport3d);  // sticky
  }
  v->entry.renders_3d = now;
}

void Mirror::scenario_moved(std::uint64_t scenario) {
  for (auto &entry : viewports_) {
    if (entry.second.scenario == scenario) {
      update_3d(&entry.second);
    }
  }
}

void Mirror::instance_leave(std::uint64_t instance) {
  const auto it = instance_scenario_.find(instance);
  if (it == instance_scenario_.end()) {
    return;
  }
  const std::uint64_t scenario = it->second;
  instance_scenario_.erase(it);
  const auto count = scenario_instances_.find(scenario);
  if (count != scenario_instances_.end() && --count->second == 0) {
    scenario_instances_.erase(count);
    scenario_moved(scenario);
  }
}

Mirror::ViewportRec *Mirror::make_viewport(std::uint64_t rid, Origin origin) {
  ViewportRec rec;
  rec.rid = rid;
  ViewportEntry &e = rec.entry;
  e.id = next_viewport_id_++;
  e.origin = origin;
  // RendererViewport::Viewport's defaults (renderer_viewport.h).
  e.has_parent = false;
  e.update = ViewportUpdate::WhenVisible;
  e.clear = ViewportClear::Always;
  e.canvas_cull_mask = 0xFFFFFFFFu;
  e.default_texture_filter = Filter::Linear;
  e.default_texture_repeat = Repeat::Disabled;
  // Its `viewport` texture: the mirror's own entry (no RID), from the shared texture counter.
  Texture texture;
  texture.id = next_texture_id_++;
  texture.kind = TextureKind::Viewport;
  texture.status = TextureStatus::Ok;
  texture.version = 1;
  texture.origin = origin;
  texture.adopted_content =
      origin == Origin::Adopted ? AdoptedContent::Current : AdoptedContent::None;
  texture.viewport_id = e.id;
  rec.texture = texture.id;
  textures_.emplace(texture.id, std::move(texture));
  viewport_by_rid_[rid] = e.id;
  return &viewports_.emplace(e.id, std::move(rec)).first->second;
}

void Mirror::free_viewport(std::uint32_t id) {
  const auto it = viewports_.find(id);
  if (it == viewports_.end()) {
    return;
  }
  viewport_by_rid_.erase(it->second.rid);
  for (auto rt = rt_viewport_.begin(); rt != rt_viewport_.end();) {
    rt = rt->second == id ? rt_viewport_.erase(rt) : std::next(rt);
  }
  for (auto &entry : viewports_) {
    ViewportEntry &child = entry.second.entry;
    if (child.has_parent && child.parent == id) {
      child.has_parent = false;  // its parent RID names nothing any more
      child.parent = 0;
    }
  }
  const std::uint32_t texture = it->second.texture;
  viewports_.erase(it);
  retire_texture(texture);  // a `freed` tombstone while something names it, gone otherwise
  ++stats_.freed;
}

int Mirror::resolve_proxy(std::uint64_t base, std::uint64_t viewport,
                          std::uint32_t *target) const {
  if (viewport != 0) {
    const auto it = viewport_by_rid_.find(viewport);
    if (it != viewport_by_rid_.end()) {
      *target = viewports_.at(it->second).texture;
      return 0;
    }
  }
  if (base != 0) {
    const auto rt = rt_viewport_.find(base);
    if (rt != rt_viewport_.end()) {
      *target = viewports_.at(rt->second).texture;
      return 1;
    }
    const auto tex = texture_by_rid_.find(base);
    if (tex != texture_by_rid_.end()) {
      const Texture *t = textures_.find(tex->second);
      if (t != nullptr && t->kind != TextureKind::Proxy) {  // Godot refuses proxy-of-proxy
        *target = tex->second;
        return 2;
      }
    }
  }
  *target = 0;
  return -1;
}

void Mirror::count_route(int route, bool adopt) {
  if (route == 0) {
    ++(adopt ? stats_.proxies_adopted : stats_.proxies_bound_adjacency);
  } else if (route == 1) {
    ++stats_.proxies_bound_rid;
  } else if (route == 2) {
    ++stats_.proxies_bound_texture;
  }
}

bool Mirror::point_proxy(std::uint32_t id, Texture *t, bool ok, std::uint32_t target) {
  const bool was_ok = t->status == TextureStatus::Ok;
  const bool changed = was_ok != ok || (ok && (!t->has_target || t->target_id != target));
  count_refs(*t, false);
  t->status = ok ? TextureStatus::Ok : TextureStatus::Unsupported;
  t->has_reason = !ok;
  t->reason = TextureReason::ProxyUnresolved;
  t->has_target = ok;
  t->target_id = ok ? target : 0;
  count_refs(*t, true);
  if (ok) {
    unresolved_untried_.erase(id);
    proxy_uses_.erase(id);
  } else {
    if (was_ok) {
      ++stats_.proxies_unresolved;  // a transition into proxy-unresolved (a new one included)
    }
    if (!t->route_tried) {
      unresolved_untried_.insert(id);
    }
  }
  return changed;
}

Mirror::Texture *Mirror::make_proxy(std::uint64_t proxy, Origin origin) {
  const auto stale = texture_by_rid_.find(proxy);
  if (stale != texture_by_rid_.end()) {
    retire_texture(stale->second);  // a recycled RID value: the old id is gone
  }
  Texture texture;
  texture.id = next_texture_id_++;
  texture.rid = proxy;
  texture.kind = TextureKind::Proxy;
  texture.status = TextureStatus::Ok;  // point_proxy decides (an unresolved start is a transition)
  texture.version = 1;
  texture.origin = origin;
  texture.adopted_content =
      origin == Origin::Adopted ? AdoptedContent::Current : AdoptedContent::None;
  texture_by_rid_[proxy] = texture.id;
  const std::uint32_t id = texture.id;
  ++stats_.proxies;
  return &textures_.emplace(id, std::move(texture));
}

void Mirror::viewport_create(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!viewports_live_ || rid == 0 || dropped_identity("viewport_create", frame)) {
    return;
  }
  const auto stale = viewport_by_rid_.find(rid);
  if (stale != viewport_by_rid_.end()) {
    free_viewport(stale->second);  // a recycled RID value: the old viewport is gone
  }
  forget_unknown(rid);  // Skip: a recycled RID value is a new object
  make_viewport(rid, Origin::Created);
  ++stats_.created;
}

void Mirror::viewport_get_texture(std::uint64_t viewport, std::uint64_t rt, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_get_texture";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  ViewportRec *v = viewport_for(viewport, kOp, frame);
  if (v == nullptr || rt == 0) {
    return;  // the dummy's render_target_get_texture is RID(): nothing to map
  }
  rt_viewport_[rt] = v->entry.id;
}

void Mirror::viewport_set_size(std::uint64_t vp, std::int32_t w, std::int32_t h,
                               std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_size";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  ViewportRec *v = viewport_for(vp, kOp, frame);
  if (v == nullptr || w < 0 || h < 0) {
    return;  // a negative size is refused (ERR_FAIL_COND)
  }
  v->entry.size_w = w;
  v->entry.size_h = h;
}

void Mirror::viewport_set_active(std::uint64_t vp, bool active, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_active";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  ViewportRec *v = viewport_for(vp, kOp, frame);
  if (v == nullptr || v->entry.active == active) {
    return;  // activating an active viewport is refused; deactivating an inactive one is a no-op
  }
  v->entry.active = active;
  if (active) {
    v->entry.active_seq = ++activation_counter_;  // kept while inactive: the latest activation
  }
}

void Mirror::viewport_set_parent_viewport(std::uint64_t vp, std::uint64_t parent,
                                          std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_parent_viewport";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  ViewportRec *v = viewport_for(vp, kOp, frame);
  if (v == nullptr) {
    return;
  }
  if (parent == 0) {
    v->entry.has_parent = false;
    v->entry.parent = 0;
  } else if (parent == root_viewport_rid_) {
    v->entry.has_parent = true;
    v->entry.parent = 0;
  } else {
    const auto it = viewport_by_rid_.find(parent);
    if (it == viewport_by_rid_.end()) {
      ++stats_.unknown_viewport_calls;
      unknown(parent, kOp, frame);
      return;
    }
    v->entry.has_parent = true;
    v->entry.parent = it->second;
  }
}

void Mirror::viewport_set_canvas_cull_mask(std::uint64_t vp, std::uint32_t mask,
                                           std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_canvas_cull_mask";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  if (ViewportRec *v = viewport_for(vp, kOp, frame)) {
    v->entry.canvas_cull_mask = mask;
  }
}

std::vector<rs2::ViewportEntry> Mirror::once_viewports() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<rs2::ViewportEntry> result;
  for (const auto &[id, viewport] : viewports_) {
    if (viewport.entry.once_seq) result.push_back(viewport.entry);
  }
  if (result.empty()) once_viewports_tracked_.store(false, std::memory_order_relaxed);
  return result;
}

std::uint32_t Mirror::allocate_once_id(OnceTable table) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  return once_id_counter(table)++;
}

std::uint32_t &Mirror::once_id_counter(OnceTable table) {
  switch (table) {
    case OnceTable::Canvas: return next_canvas_id_;
    case OnceTable::Item: return next_item_id_;
    case OnceTable::Light: return next_light_id_;
    case OnceTable::Viewport: return next_viewport_id_;
    case OnceTable::Texture: return next_texture_id_;
    case OnceTable::Mesh: return next_mesh_id_;
    case OnceTable::Skeleton: return next_skeleton_id_;
    case OnceTable::Multimesh: return next_multimesh_id_;
    case OnceTable::Material: return next_material_id_;
    case OnceTable::Shader: return next_shader_id_;
    case OnceTable::Count: break;
  }
  std::abort();
}

void Mirror::OnceIds::reserve(Mirror &mirror) {
  for (std::size_t i = 0; i < counts_.size(); ++i) {
    if (!counts_[i]) continue;
    auto &counter = mirror.once_id_counter(static_cast<OnceTable>(i));
    next_[i] = counter;
    counter += counts_[i];
    end_[i] = counter;
    mirror_ = &mirror;
  }
}

std::uint32_t Mirror::OnceIds::allocate(OnceTable table) {
  const auto i = static_cast<std::size_t>(table);
  if (next_[i] == end_[i]) std::abort();
  return next_[i]++;
}

void Mirror::OnceIds::finish() {
  if (!mirror_) return;
  std::lock_guard<std::mutex> lock(mirror_->mutex_);
  for (std::size_t i = 0; i < counts_.size(); ++i) {
    if (!counts_[i]) continue;
    auto &counter = mirror_->once_id_counter(static_cast<OnceTable>(i));
    mirror_->epoch_ += next_[i] - (end_[i] - counts_[i]);
    // Only return the unused tail if no hook has allocated beyond it.
    if (counter == end_[i]) counter = next_[i];
  }
  mirror_ = nullptr;
}

void Mirror::once_inputs(const std::set<std::uint32_t> &particles, bool reads_time) {
  std::lock_guard<std::mutex> lock(mutex_);
  once_particles_ = particles;
  once_reads_time_ = reads_time;
}

void Mirror::once_changed() {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
}

void Mirror::viewport_set_update_mode(std::uint64_t vp, std::int32_t mode, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_update_mode";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  ViewportRec *v = viewport_for(vp, kOp, frame);
  if (v == nullptr || mode < 0 || mode > static_cast<std::int32_t>(ViewportUpdate::Always)) {
    return;
  }
  v->entry.update = static_cast<ViewportUpdate>(mode);
  if (v->entry.update == ViewportUpdate::Once) {
    ++v->entry.once_seq;  // one more render owed (the dummy never flips Once to Disabled)
    once_viewports_tracked_.store(true, std::memory_order_relaxed);
  }
}

void Mirror::viewport_set_clear_mode(std::uint64_t vp, std::int32_t mode, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_clear_mode";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  ViewportRec *v = viewport_for(vp, kOp, frame);
  if (v == nullptr || mode < 0 || mode > static_cast<std::int32_t>(ViewportClear::NextFrame)) {
    return;
  }
  v->entry.clear = static_cast<ViewportClear>(mode);
  if (v->entry.clear == ViewportClear::NextFrame) {
    ++v->entry.clear_seq;
  }
}

void Mirror::viewport_set_disable_3d(std::uint64_t vp, bool on, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_disable_3d";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  if (ViewportRec *v = viewport_for(vp, kOp, frame)) {
    v->disable_3d = on;
    update_3d(v);
  }
}

void Mirror::viewport_set_disable_2d(std::uint64_t vp, bool on, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_disable_2d";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  if (ViewportRec *v = viewport_for(vp, kOp, frame)) {
    v->entry.disable_2d = on;
  }
}

void Mirror::viewport_attach_camera(std::uint64_t vp, std::uint64_t camera, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_attach_camera";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  if (ViewportRec *v = viewport_for(vp, kOp, frame)) {
    v->camera = camera;
    v->adopt_camera = false;
    update_3d(v);
  }
}

void Mirror::viewport_set_scenario(std::uint64_t vp, std::uint64_t scenario, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_scenario";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  if (ViewportRec *v = viewport_for(vp, kOp, frame)) {
    v->scenario = scenario;
    v->adopt_world = false;
    update_3d(v);
  }
}

void Mirror::viewport_set_transparent_background(std::uint64_t vp, bool on, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_transparent_background";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  if (ViewportRec *v = viewport_for(vp, kOp, frame)) {
    v->entry.transparent = on;
  }
}

void Mirror::viewport_set_use_hdr_2d(std::uint64_t vp, bool on, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_use_hdr_2d";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  if (ViewportRec *v = viewport_for(vp, kOp, frame)) {
    v->entry.hdr_2d = on;
    if (on) {
      session_unsupported(kOp, UnsupportedReason::ViewportHdr2d);  // sticky
    }
  }
}

void Mirror::viewport_set_snap_2d_transforms(std::uint64_t vp, bool on, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_snap_2d_transforms_to_pixel";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  if (ViewportRec *v = viewport_for(vp, kOp, frame)) {
    v->entry.snap_2d_transforms = on;
  }
}

void Mirror::viewport_set_snap_2d_vertices(std::uint64_t vp, bool on, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_snap_2d_vertices_to_pixel";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  if (ViewportRec *v = viewport_for(vp, kOp, frame)) {
    v->entry.snap_2d_vertices = on;
  }
}

void Mirror::viewport_set_msaa_2d(std::uint64_t vp, std::int32_t msaa, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_msaa_2d";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  ViewportRec *v = viewport_for(vp, kOp, frame);
  if (v == nullptr || msaa < 0 || msaa > 3) {
    return;  // RS::ViewportMSAA 0..3 (MSAA_MAX is a count, not a mode)
  }
  v->entry.msaa_2d = static_cast<std::uint8_t>(msaa);
  if (msaa != 0) {
    session_unsupported(kOp, UnsupportedReason::ViewportMsaa2d);  // sticky
  }
}

void Mirror::instance_set_scenario(std::uint64_t instance, std::uint64_t scenario,
                                   std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "instance_set_scenario";
  if (!viewports_live_ || instance == 0 || dropped(kOp, frame)) {
    return;
  }
  const auto it = instance_scenario_.find(instance);
  if (it != instance_scenario_.end() && it->second == scenario) {
    return;
  }
  instance_leave(instance);
  if (scenario != 0) {
    instance_scenario_[instance] = scenario;
    if (++scenario_instances_[scenario] == 1) {
      scenario_moved(scenario);
    }
  }
}

void Mirror::texture_proxy_create(std::uint64_t proxy, std::uint64_t base,
                                  std::uint64_t adjacent_viewport, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!viewports_live_ || proxy == 0 || dropped_identity("texture_proxy_create", frame)) {
    return;
  }
  std::uint32_t target = 0;
  const int route = resolve_proxy(base, adjacent_viewport, &target);
  Texture *t = make_proxy(proxy, Origin::Created);
  point_proxy(t->id, t, route >= 0, target);
  if (recover_commands_ && route < 0 && base != 0)
    note_recover_locked(base, {t->id, 4, nullptr, 0, t->version});
  count_route(route, false);
}

void Mirror::texture_proxy_update(std::uint64_t proxy, std::uint64_t base,
                                  std::uint64_t adjacent_viewport, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "texture_proxy_update";
  if (!viewports_live_ || dropped(kOp, frame)) {
    return;
  }
  const auto it = texture_by_rid_.find(proxy);
  if (it == texture_by_rid_.end()) {
    return;  // a proxy the mirror never met: adoption reads the registry's latest pointing
  }
  const std::uint32_t id = it->second;
  const Texture *seen = textures_.find(id);
  if (seen == nullptr || seen->kind != TextureKind::Proxy) {
    return;  // GLES3 refuses texture_proxy_update on a non-proxy
  }
  std::uint32_t target = 0;
  const int route = resolve_proxy(base, adjacent_viewport, &target);
  Texture *t = textures_.mut(id);  // HC4b: marks
  t->route_tried = false;          // re-pointed: the node route may try it again
  const bool was_untried = unresolved_untried_.count(id) != 0;
  const bool changed = point_proxy(id, t, route >= 0, target);
  if (changed) {
    ++t->version;
    count_route(route, false);
  }
  if (recover_commands_ && route < 0) {
    // A pending-to-pending rebind also invalidates the earlier dependency's version token.
    if (!changed) ++t->version;
    if (base != 0) note_recover_locked(base, {id, 4, nullptr, 0, t->version});
  }
  if (!was_untried && unresolved_untried_.count(id) != 0) {
    queue_existing_consumers(id);  // turned unresolved under consumers recorded earlier: once
  }
}

void Mirror::queue_existing_consumers(std::uint32_t id) {
  // One scan at the event (a re-point into unresolved), never per frame: the first item whose
  // command or instance parameter names the proxy, else whether a material parameter or a canvas
  // texture's diffuse does (no item).
  for (const auto &entry : items_.all()) {
    ++stats_.node_route_scan_items;
    for (const Command &command : entry.second.state.commands) {
      if (names_texture(command) && command.has_tex && command.tex == id) {
        queue_proxy_use(id, entry.second.rid);
        return;
      }
    }
    for (const auto &param : entry.second.instance_params) {
      if (param.second.has_tex && param.second.tex == id) {
        queue_proxy_use(id, entry.second.rid);
        return;
      }
    }
  }
  for (const auto &entry : materials_) {
    for (const auto &param : entry.second.params) {
      if (param.second.ok && param.second.param.has_tex && param.second.param.tex == id) {
        queue_proxy_use(id, 0);
        return;
      }
    }
  }
  for (const auto &light : lights_) {
    const auto texture = texture_by_rid_.find(light.second.texture_rid);
    if (texture != texture_by_rid_.end() && texture->second == id) {
      queue_proxy_use(id, 0);
      return;
    }
  }
  for (const auto &entry : textures_) {
    if (entry.second.kind == TextureKind::Canvas && entry.second.has_diffuse &&
        entry.second.diffuse_id == id) {
      queue_proxy_use(id, 0);
      return;
    }
  }
}

std::vector<Mirror::UnresolvedProxyUse> Mirror::unresolved_proxy_uses() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<UnresolvedProxyUse> out;
  if (proxy_uses_.empty()) {
    return out;  // no consumer event since the last call: nothing to route
  }
  if (viewports_live_) {
    out.reserve(proxy_uses_.size());
    for (const auto &use : proxy_uses_) {
      const Texture *t = unresolved_untried_.count(use.first) != 0 ? textures_.find(use.first)
                                                                   : nullptr;
      if (t != nullptr && t->rid != 0) {
        out.push_back({t->rid, use.second});
      }
    }
  }
  proxy_uses_.clear();
  return out;
}

std::vector<Mirror::UnresolvedProxyUse> Mirror::still_unresolved(
    std::vector<UnresolvedProxyUse> uses) const {
  std::lock_guard<std::mutex> lock(mutex_);
  uses.erase(std::remove_if(uses.begin(), uses.end(),
                            [this](const UnresolvedProxyUse &use) {
                              const auto it = texture_by_rid_.find(use.proxy);
                              return it == texture_by_rid_.end() ||
                                     unresolved_untried_.count(it->second) == 0;
                            }),
             uses.end());
  return uses;
}

void Mirror::proxy_node_route_result(std::uint64_t proxy, std::uint64_t viewport,
                                     std::uint64_t frame) {
  (void)frame;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!viewports_live_) {
    return;
  }
  const auto it = texture_by_rid_.find(proxy);
  if (it == texture_by_rid_.end()) {
    return;
  }
  const std::uint32_t id = it->second;
  const Texture *seen = textures_.find(id);
  if (seen == nullptr || seen->kind != TextureKind::Proxy ||
      seen->status != TextureStatus::Unsupported || seen->route_tried) {
    return;  // bound meanwhile, or already tried for this pointing
  }
  ++stats_.node_route_tried;
  unresolved_untried_.erase(id);
  proxy_uses_.erase(id);
  const auto vp = viewport != 0 ? viewport_by_rid_.find(viewport) : viewport_by_rid_.end();
  if (vp == viewport_by_rid_.end()) {
    textures_.unmarked().at(id).route_tried = true;  // no wire change: stays proxy-unresolved
    return;
  }
  ++epoch_;
  Texture *t = textures_.mut(id);
  t->route_tried = true;
  point_proxy(id, t, true, viewports_.at(vp->second).texture);
  ++t->version;
  ++stats_.proxies_bound_node_route;
}

void Mirror::adopt_viewport(const AdoptedViewport &v, std::uint64_t frame) {
  (void)frame;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!viewports_live_ || v.rid == 0 || viewport_by_rid_.count(v.rid) != 0 ||
      (v.rid == root_viewport_rid_ && root_viewport_rid_ != 0)) {
    return;
  }
  ++epoch_;
  forget_unknown(v.rid);
  ViewportRec *rec = make_viewport(v.rid, Origin::Adopted);
  ViewportEntry &e = rec->entry;
  if (v.parent != 0 && v.parent == root_viewport_rid_) {
    e.has_parent = true;
    e.parent = 0;
  } else if (v.parent != 0) {
    const auto parent = viewport_by_rid_.find(v.parent);
    e.has_parent = parent != viewport_by_rid_.end();  // the walk adopts a parent first
    e.parent = e.has_parent ? parent->second : 0;
  }
  if (v.active) {
    e.active = true;
    e.active_seq = ++activation_counter_;  // tree order (Q4)
  }
  e.size_w = std::max<std::int32_t>(v.width, 0);
  e.size_h = std::max<std::int32_t>(v.height, 0);
  e.transparent = v.transparent;
  if (v.update_mode >= 0 && v.update_mode <= static_cast<std::int32_t>(ViewportUpdate::Always)) {
    e.update = static_cast<ViewportUpdate>(v.update_mode);
  }
  if (e.update == ViewportUpdate::Once) {
    e.once_seq = 1;  // an adopted `once` viewport has once_seq 1
    once_viewports_tracked_.store(true, std::memory_order_relaxed);
  }
  if (v.clear_mode >= 0 && v.clear_mode <= static_cast<std::int32_t>(ViewportClear::NextFrame)) {
    e.clear = static_cast<ViewportClear>(v.clear_mode);
  }
  if (e.clear == ViewportClear::NextFrame) {
    e.clear_seq = 1;  // as once_seq: the one clear the host still owes
  }
  e.disable_2d = v.disable_2d;
  rec->disable_3d = v.disable_3d;
  // D9: with the scenario known, the world test is the mirror's own membership (pre-arm instances
  // seeded at the arm), so later taps and frees keep it exact; `renders_3d` stands in otherwise.
  rec->scenario = v.scenario;
  rec->adopt_camera = v.has_camera || v.renders_3d;
  rec->adopt_world = v.renders_3d && v.scenario == 0;
  update_3d(rec);
  e.hdr_2d = v.hdr_2d;
  if (v.hdr_2d) {
    session_unsupported("viewport_set_use_hdr_2d", UnsupportedReason::ViewportHdr2d);
  }
  if (v.msaa_2d >= 1 && v.msaa_2d <= 3) {
    e.msaa_2d = static_cast<std::uint8_t>(v.msaa_2d);
    session_unsupported("viewport_set_msaa_2d", UnsupportedReason::ViewportMsaa2d);
  }
  e.canvas_cull_mask = v.canvas_cull_mask;
  if (v.default_filter > 0 &&
      v.default_filter <= static_cast<std::int32_t>(Filter::LinearMipmapsAnisotropic)) {
    e.default_texture_filter = static_cast<Filter>(v.default_filter);
  }
  if (v.default_repeat > 0 && v.default_repeat <= static_cast<std::int32_t>(Repeat::Mirror)) {
    e.default_texture_repeat = static_cast<Repeat>(v.default_repeat);
  }
  e.snap_2d_transforms = v.snap_transforms;
  e.snap_2d_vertices = v.snap_vertices;
  e.global_xform = v.global_xform;
  ++stats_.adopted;
  if (v.default_proxy != 0 && texture_by_rid_.count(v.default_proxy) == 0) {
    const std::uint32_t target = rec->texture;
    Texture *t = make_proxy(v.default_proxy, Origin::Adopted);
    point_proxy(t->id, t, true, target);
    count_route(0, true);
    if (!recover_index_.empty() || !staged_recover_index_.empty())
      resolve_recover_locked(v.default_proxy, RecoverBy::Adopt);
  }
}

void Mirror::seed_scenario_instances(
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> &members, std::uint64_t frame) {
  (void)frame;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!viewports_live_) {
    return;
  }
  std::set<std::uint64_t> occupied;  // scenarios that gained their first instance
  for (const auto &member : members) {
    if (member.first == 0 || member.second == 0 || instance_scenario_.count(member.first) != 0) {
      continue;
    }
    instance_scenario_[member.first] = member.second;
    if (++scenario_instances_[member.second] == 1) {
      occupied.insert(member.second);
    }
  }
  if (!occupied.empty()) {
    ++epoch_;
    for (const std::uint64_t scenario : occupied) {
      scenario_moved(scenario);
    }
  }
}

void Mirror::adopt_proxy(std::uint64_t proxy, std::uint64_t base, std::uint64_t viewport,
                         std::uint64_t frame) {
  (void)frame;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!viewports_live_ || proxy == 0 || texture_by_rid_.count(proxy) != 0) {
    return;  // adoption only ever names a RID the table does not hold
  }
  ++epoch_;
  std::uint32_t target = 0;
  const int route = resolve_proxy(base, viewport, &target);
  Texture *t = make_proxy(proxy, Origin::Adopted);
  point_proxy(t->id, t, route >= 0, target);
  if (recover_commands_ && route < 0 && base != 0)
    note_recover_locked(base, {t->id, 4, nullptr, 0, t->version});
  count_route(route, true);
  if (!recover_index_.empty() || !staged_recover_index_.empty())
    resolve_recover_locked(proxy, RecoverBy::Adopt);
}

}  // namespace rs
}  // namespace grc
