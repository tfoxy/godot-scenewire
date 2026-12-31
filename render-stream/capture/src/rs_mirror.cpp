#include "rs_mirror.h"

#include "engine_profile.h"
#include "rs_command_digest.h"
#include "rs_flipbooks.h"
#include "rs_texture_delivery.h"
#include "rs_texture_release.h"
#include "rs_texture_worker.h"

#include <algorithm>
#include <atomic>
#include <cmath>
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

namespace rs_mirror_impl {
// HC4a: the shadow oracle's test defaults (Mirror::set_default_hc_shadow) and its account.
constinit std::atomic<bool> g_default_hc_shadow{false};
constinit std::atomic<std::uint64_t> g_hc_shadow_mismatches{0};
}  // namespace rs_mirror_impl

namespace {

void erase_id(std::vector<std::uint32_t> *list, std::uint32_t id) {
  const auto it = std::find(list->begin(), list->end(), id);
  if (it != list->end()) {
    list->erase(it);
  }
}

}  // namespace

Mirror::Mirror() {
  reset();
  hc_shadow_ = g_default_hc_shadow.load();  // HC4a: tests only (set_default_hc_shadow)
}

Mirror::Mirror(ProcessWide) : process_wide_(true) {
  reset();
  hc_shadow_ = g_default_hc_shadow.load();
}

void Mirror::reset() {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  hint_watched_.clear();  // a new stream watches its own creates
  recover_commands_ = false;
  recover_on_ = false;
  recover_republish_ = true;
  recover_index_.clear();
  staged_recover_index_.clear();
  staged_refused_.clear();
  recover_entries_ = recover_peak_ = 0;
  recover_counts_ = RecoverIndexReport();
  material_refs_queue_on_ = false;  // LAR3: adoption's arm turns the pending queue on again
  material_refs_queue_.clear();
  material_refs_queued_.store(false, std::memory_order_release);
  ppm_queue_on_ = false;  // LAR4: likewise the process-material queue
  ppm_queue_.clear();
  ppm_queue_materials_.clear();
  ppm_scans_ = 0;
  ppm_queued_.store(false, std::memory_order_release);
  drop_frame_ = 0;
  omit_op_.clear();
  omit_armed_.store(false, std::memory_order_release);
  if (process_wide_) {
    texture_release_set_mirror_bit(kMirrorOmitArmed, false);  // after the disarm
  }
  omit_from_frame_ = 0;
  perturb_glyph_frame_ = 0;
  perturb_vertex_frame_ = 0;
  degenerate_host_size_ = false;
  global_reference_ = kIdentityXform;
  global_current_ = kIdentityXform;
  snap_transforms_ = false;
  snap_vertices_ = false;
  rejudged_.clear();  // a new stream's log never held the old shaders
  root_start_ = rs2::RootView();
  canvas_texture_headless_ = false;
  canvas_texture_created_ = false;
  mapped_canvases_.clear();
  map_rids_.clear();
  shading_nonfinite_logged_ = false;
  unknown_policy_ = UnknownItemPolicy::Strict;
  max_items_ = kMaxLiveItems;
  max_commands_ = kMaxCommandsPerItem;
  unknown_rids_.clear();
  next_canvas_id_ = kRootCanvasId + 1;
  next_item_id_ = 1;
  root_viewport_rid_ = 0;
  canvases_.clear();
  items_.clear();
  for (RefCounts *counts : {&refs_.textures, &refs_.meshes, &refs_.multimeshes, &refs_.particles}) {
    counts->holders.clear();  // the tables below restart their ids
  }
  canvas_by_rid_.clear();
  item_by_rid_.clear();
  command_pool_.clear();
  digest_scratch_.release();
  repeat_sources_ = 0;
  repeat_refused_ = {};
  untracked_items_.clear();
  clear_live_basis();
  textures_.clear();
  texture_by_rid_.clear();
  next_texture_id_ = 1;
  meshes_.clear();
  mesh_by_rid_.clear();
  next_mesh_id_ = 1;
  skeletons_.clear();
  next_skeleton_id_ = 1;
  lights_.clear();
  canvas_lights_.clear();
  light_viewport_canvases_.clear();
  light_canvas_first_attach_.clear();
  next_light_canvas_attach_ = 0;
  next_light_id_ = 1;
  light_nonfinite_logged_ = false;
  multimeshes_.clear();
  multimesh_by_rid_.clear();
  next_multimesh_id_ = 1;
  stale_buffer_multimesh_ = 0;
  multimesh_notes_.clear();
  particles_.clear();
  particles_by_rid_.clear();
  next_particles_id_ = 1;
  drop_restart_done_ = false;
  particles_notes_.clear();
  pending_emits_.clear();
  emit_tail_.reset();
  shaders_.clear();
  shader_by_rid_.clear();
  next_shader_id_ = 1;
  materials_.clear();
  material_by_rid_.clear();
  next_material_id_ = 1;
  shader_policy_ = ShaderPolicy::Source;
  perturb_shader_frame_ = 0;
  stale_dynamic_mesh_ = 0;
  dynamic_hash_readers_ = true;  // HC3
  serving_index_ = true;
  default_filter_ = Filter::Linear;
  default_repeat_ = Repeat::Disabled;
  viewports_.clear();  // VS2 (viewports_live_ survives)
  once_viewports_tracked_.store(false, std::memory_order_relaxed);
  once_particles_.clear();
  once_reads_time_ = false;
  viewport_by_rid_.clear();
  rt_viewport_.clear();
  next_viewport_id_ = 1;
  activation_counter_ = 0;
  instance_scenario_.clear();
  scenario_instances_.clear();
  unresolved_untried_.clear();
  proxy_uses_.clear();
  failures_.clear();
  session_unsupported_.clear();
  stats_ = MirrorStats();
  // canvas2d: the globals outlive a stream, but what was published of them does not: a sampler is
  // known only while this stream's table has its texture.
  pub_globals_.reset();
  pub_global_types_.clear();
  global_samplers_.clear();
  globals_dirty_ = true;
  if (canvas2d_) publish_globals();
  // HC4a: the next snapshot rebuilds the published tables (items_.clear() marked every item).
  pub_valid_ = false;
  withheld_prev_.clear();
  hc_stale_derived_used_ = false;
  hc_shadow_failure_.clear();
  hc_shadow_have_prev_ = false;
  hc_shadow_prev_ = Snapshot();
  hc_shadow_prev_full_ = Snapshot();
  hc_shadow_prev_captured_ = Captured();

  // Canvas 1 always exists, so every snapshot has its root canvas
  // (the root-canvas invariant), even when the root query
  // failed and no RID is bound to it.
  Canvas root;
  root.state.id = kRootCanvasId;
  root.state.origin = Origin::RootQuery;
  root.state.role = CanvasRole::Root;
  root.state.attached = true;
  canvases_.emplace(kRootCanvasId, std::move(root));
}

void Mirror::set_root(std::uint64_t viewport_rid, std::uint64_t canvas_rid,
                      const Xform &canvas_xform) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  Canvas &root = canvases_.at(kRootCanvasId);
  if (root.rid != 0) {
    canvas_by_rid_.erase(root.rid);
  }
  root_viewport_rid_ = viewport_rid;
  root.rid = canvas_rid;
  root.state.xform = canvas_xform;
  if (canvas_rid != 0) {
    canvas_by_rid_[canvas_rid] = kRootCanvasId;
    if (canvas2d_ >= 3) light_viewport_attach(viewport_rid, kRootCanvasId);
  }
}

void Mirror::fail_root_query(const std::string &detail) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  fail(FailureReason::RootQueryFailed, detail);
}

void Mirror::fail_root_size_enforce(const std::string &detail) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  fail(FailureReason::RootSizeEnforceFailed, detail);
}

void Mirror::set_degenerate_host_size(bool on) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  degenerate_host_size_ = on;
}

void Mirror::set_canvas_texture_headless(bool on) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  canvas_texture_headless_ = on;
}

void Mirror::set_unknown_item_policy(UnknownItemPolicy policy) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  unknown_policy_ = policy;
  pub_valid_ = false;  // HC4a: what is published depends on it; rebuild
}

void Mirror::set_drop_frame(std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  drop_frame_ = frame;
}

void Mirror::set_omit_op(const std::string &op, std::uint64_t from_frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  const bool armed = !op.empty();
  // kMirrorOmitArmed is never clear while the sabotage is armed: set before arming, cleared after
  // disarming (rs_texture_release.h).
  if (process_wide_ && armed) {
    texture_release_set_mirror_bit(kMirrorOmitArmed, true);
  }
  omit_op_ = op;
  omit_armed_.store(armed, std::memory_order_release);
  omit_from_frame_ = from_frame;
  if (process_wide_ && !armed) {
    texture_release_set_mirror_bit(kMirrorOmitArmed, false);
  }
}

void Mirror::set_perturb_glyph(std::uint64_t from_frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  perturb_glyph_frame_ = from_frame;
}

void Mirror::set_perturb_vertex(std::uint64_t from_frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  perturb_vertex_frame_ = from_frame;
}

void Mirror::set_v11(const V11Options &options) {
  std::lock_guard<std::mutex> lock(mutex_);
  v11_ = options;
  pub_valid_ = false;  // HC4a: the published content_versions depend on it; rebuild
}

void Mirror::set_dynamic_hash_readers(bool readers, bool serving) {
  std::lock_guard<std::mutex> lock(mutex_);
  dynamic_hash_readers_ = readers;
  if (serving_index_ != serving) {
    serving_index_ = serving;
    pub_valid_ = false;  // Rebuild ownership even when the mesh itself is unchanged.
  }
}

void Mirror::set_carry_shader_time(bool carry) {
  std::lock_guard<std::mutex> lock(mutex_);
  carry_shader_time_ = carry;
}

void Mirror::set_shader_time(double time) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!carry_shader_time_ || time == shader_time_) {
    return;
  }
  shader_time_ = time;
  if (once_reads_time_) {
    ++epoch_;
    return;
  }
  for (const auto &entry : shaders_) {
    if (reads_time(entry.second)) {
      ++epoch_;  // a TIME reader's picture moves with the time alone
      return;
    }
  }
}

std::uint64_t Mirror::epoch() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return epoch_;
}

// --- helpers (mutex_ held) ----------------------------------------------------

bool Mirror::dropped(const char *op, std::uint64_t frame) {
  if (omit_op_matches(op, frame)) {
    ++stats_.dropped_omit_op;
    return true;
  }
  if (drop_frame_ != 0 && frame == drop_frame_) {
    ++stats_.dropped_omit_update;
    return true;
  }
  ++epoch_;
  return false;
}

Mirror::Item *Mirror::find_item(std::uint64_t rid) {
  const auto it = item_by_rid_.find(rid);
  if (it == item_by_rid_.end()) {
    return nullptr;
  }
  // HC6: the entry pointer directly, no items_ lookup. HC4a: a hook that looks an item up for
  // writing marks it.
  items_.mark(it->second.item);
  return it->second.item;
}

bool Mirror::find_target(std::uint64_t rid, Target *out) const {
  if (rid == 0) {
    return false;
  }
  const auto item = item_by_rid_.find(rid);
  if (item != item_by_rid_.end()) {
    *out = {Kind::Item, item->second.id};
    return true;
  }
  const auto canvas = canvas_by_rid_.find(rid);
  if (canvas != canvas_by_rid_.end()) {
    *out = {Kind::Canvas, canvas->second};
    return true;
  }
  return false;
}

Mirror::Item *Mirror::item_for(std::uint64_t rid, const char *op, std::uint64_t frame) {
  Item *item = find_item(rid);
  if (item != nullptr) {
    return item;
  }
  if (untracked_items_.count(rid) != 0) {
    // Not tracked because the live-item cap was hit; that is already a
    // mirror-capacity failure, not a second, misleading pre-existing one.
    ++stats_.ignored_untracked;
    return nullptr;
  }
  unknown(rid, op, frame);
  return nullptr;
}

void Mirror::unknown(std::uint64_t rid, const char *op, std::uint64_t frame) {
  if (skip_unknown()) {
    // Not a failure. The call is counted and not applied; the RID
    // stays unknown until it is freed. Only the first one is logged (a late-joined game names
    // thousands).
    ++stats_.unknown_calls;
    if (rid != 0 && unknown_rids_.insert(rid).second) {
      ++stats_.unknown_rids_named;
      if (stats_.unknown_rids_named == 1) {
        log_line("unknown (skipped) rid=" + u64(rid) + " op=" + op + " frame=" + u64(frame));
      }
    }
    return;
  }
  for (const Failure &failure : failures_) {
    if (failure.reason == FailureReason::PreExistingObject) {
      return;  // first event only; the failure is sticky
    }
  }
  const std::string detail = "rid=" + u64(rid) + " op=" + op + " frame=" + u64(frame);
  log_line("unknown " + detail);
  fail(FailureReason::PreExistingObject, detail);
}

void Mirror::fail(FailureReason reason, const std::string &detail) {
  for (const Failure &failure : failures_) {
    if (failure.reason == reason) {
      return;
    }
  }
  failures_.push_back({reason, detail});
}

void Mirror::session_unsupported(const char *op, UnsupportedReason reason) {
  for (const UnsupportedRef &entry : session_unsupported_) {
    if (entry.reason == reason && entry.op == op) {
      return;
    }
  }
  UnsupportedRef entry;
  entry.op = op;
  entry.has_item = false;
  entry.reason = reason;
  session_unsupported_.push_back(std::move(entry));
}

std::vector<std::uint32_t> *Mirror::children_of(ParentKind kind, std::uint32_t id) {
  if (kind == ParentKind::Canvas) {
    const auto it = canvases_.find(id);
    return it != canvases_.end() ? &it->second.state.items : nullptr;
  }
  if (kind == ParentKind::Item) {
    Item *parent = items_.mut(id);  // HC4a: its child list is about to change
    return parent != nullptr ? &parent->state.children : nullptr;
  }
  return nullptr;
}

void Mirror::detach(Item *item) {
  std::vector<std::uint32_t> *list = children_of(item->state.parent.kind, item->state.parent.id);
  if (list != nullptr) {
    erase_id(list, item->state.id);
  }
  item->state.parent = ParentRef();
  item->unknown_parent = 0;
}

// --- unknown RIDs under Skip ------------------------------------

bool Mirror::is_withheld(const Item &item) const {
  const Item *cur = &item;
  // Bounded: a parent cycle (which the server does not refuse) never reaches an unknown RID.
  for (std::size_t steps = 0; steps <= items_.size(); ++steps) {
    if (cur->unknown_parent != 0) {
      return true;
    }
    if (cur->state.parent.kind != ParentKind::Item) {
      return false;
    }
    const Item *parent = items_.find(cur->state.parent.id);
    if (parent == nullptr) {
      return false;
    }
    cur = parent;
  }
  return false;
}

std::set<std::uint32_t> Mirror::withheld_ids() const {
  std::set<std::uint32_t> out;
  if (!skip_unknown()) {
    return out;
  }
  // P3-CAP: is_withheld() is true only on a chain through an item with an unknown parent; with
  // none, nothing is withheld and the per-item parent walks are skipped.
  bool any_unknown_parent = false;
  for (const auto &entry : items_.all()) {
    if (entry.second.unknown_parent != 0) {
      any_unknown_parent = true;
      break;
    }
  }
  if (!any_unknown_parent) {
    return out;
  }
  for (const auto &entry : items_.all()) {
    if (is_withheld(entry.second)) {
      out.insert(entry.first);
    }
  }
  return out;
}

void Mirror::rekey_subtree(std::uint32_t root_id) {
  // Pre-order walk of the subtree (a visited set guards against parent cycles).
  std::vector<std::uint32_t> order;
  std::set<std::uint32_t> seen;
  std::vector<std::uint32_t> stack = {root_id};
  while (!stack.empty()) {
    const std::uint32_t id = stack.back();
    stack.pop_back();
    const Item *found = items_.find(id);
    if (found == nullptr || !seen.insert(id).second) {
      continue;
    }
    order.push_back(id);
    const std::vector<std::uint32_t> &children = found->state.children;
    for (auto child = children.rbegin(); child != children.rend(); ++child) {
      stack.push_back(*child);
    }
  }
  // On entry, retire IDs already seen by a receiver.
  std::map<std::uint32_t, std::uint32_t> renamed;
  for (std::uint32_t id : order) {
    if (items_.find(id)->published) {
      renamed[id] = next_item_id_++;
    }
  }
  rekey_items(renamed);
}

void Mirror::rekey_items(const std::map<std::uint32_t, std::uint32_t> &renamed) {
  if (renamed.empty()) return;
  const auto rename = [&renamed](std::uint32_t id) {
    const auto it = renamed.find(id);
    return it == renamed.end() ? id : it->second;
  };

  // Update both ends of each link, including neighbors keeping their IDs. Rewrite each
  // container once, in place, so siblings keep their drawing order.
  std::set<std::pair<ParentKind, std::uint32_t>> parents;
  for (const auto &[id, fresh] : renamed) {
    const auto &state = items_.find(id)->state;
    parents.emplace(state.parent.kind, state.parent.id);
    for (const auto child : state.children) {
      if (!renamed.count(child)) items_.mut(child)->state.parent.id = fresh;
    }
  }
  for (const auto &[kind, id] : parents) {
    if (auto *list = children_of(kind, id)) {
      for (auto &child : *list) child = rename(child);
    }
  }

  for (auto *index : {&recover_index_, &staged_recover_index_}) {
    index->for_each([&](const auto &entry) {
      for (auto &dep : index->find(entry.first)->second) {
        // Only draws and instance parameters have item owners.
        if (dep.kind == 1 || dep.kind == 3) dep.owner = rename(dep.owner);
      }
    });
  }

  for (const auto &[id, fresh] : renamed) {
    Item item = std::move(*items_.mut(id));
    items_.erase(id);
    item.state.id = fresh;
    item.published = false;
    if (item.state.parent.kind == ParentKind::Item)
      item.state.parent.id = rename(item.state.parent.id);
    Item &placed = items_.emplace(fresh, std::move(item));
    item_by_rid_[placed.rid] = {fresh, &placed};
  }
  stats_.rekeyed_items += renamed.size();
}

bool Mirror::forget_unknown(std::uint64_t rid) {
  if (!skip_unknown() || unknown_rids_.erase(rid) == 0) {
    return false;
  }
  std::vector<std::uint32_t> orphans;
  for (const auto &entry : items_.all()) {
    if (entry.second.unknown_parent == rid) {
      orphans.push_back(entry.first);
    }
  }
  for (std::uint32_t id : orphans) {
    items_.mut(id)->unknown_parent = 0;  // orphaned: no parent, as renderer_canvas_cull.cpp does
  }
  return true;
}

// --- identity -------------------------------------------------------------------

void Mirror::canvas_create(std::uint64_t rid, std::uint64_t frame) {
  create_canvas(rid, frame, Origin::Created);
}

void Mirror::canvas_item_create(std::uint64_t rid, std::uint64_t frame) {
  create_item(rid, frame, Origin::Created);
}

void Mirror::adopt_canvas(std::uint64_t rid, std::uint64_t frame) {
  create_canvas(rid, frame, Origin::Adopted);
}

void Mirror::adopt_item(std::uint64_t rid, std::uint64_t frame) {
  create_item(rid, frame, Origin::Adopted);
}

void Mirror::set_caps(std::size_t max_items, std::size_t max_commands) {
  std::lock_guard<std::mutex> lock(mutex_);
  max_items_ = max_items;
  max_commands_ = max_commands;
}

void Mirror::create_canvas(std::uint64_t rid, std::uint64_t frame, Origin origin) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || dropped_identity("canvas_create", frame)) {
    return;
  }
  if (canvases_.size() >= max_items_) {
    ++stats_.dropped_capacity;
    fail(FailureReason::MirrorCapacity,
         "live canvases > " + u64(max_items_) + " rid=" + u64(rid) + " frame=" + u64(frame));
    return;
  }
  forget_unknown(rid);  // Skip: a recycled RID value is a new object
  Canvas canvas;
  canvas.rid = rid;
  canvas.state.id = next_canvas_id_++;
  canvas.state.origin = origin;
  canvas.state.role = CanvasRole::None;
  canvas.state.attached = false;
  canvas_by_rid_[rid] = canvas.state.id;
  canvases_.emplace(canvas.state.id, std::move(canvas));
}

void Mirror::create_item(std::uint64_t rid, std::uint64_t frame, Origin origin) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || dropped_identity("canvas_item_create", frame)) {
    return;
  }
  if (items_.size() >= max_items_) {
    ++stats_.dropped_capacity;
    untracked_items_.insert(rid);
    fail(FailureReason::MirrorCapacity,
         "live items > " + u64(max_items_) + " rid=" + u64(rid) + " frame=" + u64(frame));
    return;
  }
  forget_unknown(rid);  // Skip: a recycled RID value is a new object
  Item item;
  item.rid = rid;
  item.state.id = next_item_id_++;
  item.state.origin = origin;
  const std::uint32_t id = item.state.id;
  Item &placed = items_.emplace(id, std::move(item));
  item_by_rid_[rid] = {id, &placed};  // HC6: the entry's node, stable until erased
}

void Mirror::free_rid(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  free_rid_locked(rid, frame);
}

bool Mirror::free_rid_unless(std::uint64_t rid, std::uint64_t frame, bool multimeshes,
                             bool particles) {
  std::lock_guard<std::mutex> lock(mutex_);
  if ((multimeshes && multimesh_by_rid_.count(rid) != 0) ||
      (particles && particles_by_rid_.count(rid) != 0)) {
    return false;
  }
  free_rid_locked(rid, frame);
  return true;
}

void Mirror::free_rid_locked(std::uint64_t rid, std::uint64_t frame) {
  if (omit_op_matches("free", frame)) {
    // omit-op `free`: the item (or canvas) stays, with its parent link and
    // its place in its parent's list.
    ++stats_.dropped_omit_op;
    return;
  }
  if (!root_calls_.empty()) {
    root_calls_.erase(rid);  // canvas2d: a freed viewport's setter records
  }
  if (canvas2d_ >= 3) {
    light_viewport_canvases_.erase(rid);
    if (light_free(rid)) {
      ++epoch_;
      return;
    }
  }
  if (canvas2d_ >= 2 && skeletons_.erase(rid)) {
    ++epoch_;
    update_skeleton_items(rid, true);
    return;
  }
  global_texture_gone(rid);
  forget_map_rid(rid);
  if (Item *item = find_item(rid)) {
    ++epoch_;
    // renderer_canvas_cull.cpp:2585-2600: leave the parent, orphan the children.
    detach(item);
    for (std::uint32_t child : item->state.children) {
      if (Item *orphan = items_.mut(child)) {
        orphan->state.parent = ParentRef();
      }
    }
    const std::uint32_t id = item->state.id;
    item_by_rid_.erase(rid);
    count_refs(*item, false);
    repeat_sources_ -= item->repeat.active() ? 1 : 0;
    const std::vector<std::uint32_t> orphans =
        item->repeated || repeat_sources_ != 0 ? item->state.children : std::vector<std::uint32_t>();
    items_.erase(id);
    for (const std::uint32_t child : orphans) {
      repeat_mark(child);
    }
    for (auto &use : proxy_uses_) {
      if (use.second == rid) use.second = 0;  // VS2: a freed consumer has no node to search
    }
    return;
  }
  const auto canvas_it = canvas_by_rid_.find(rid);
  if (canvas_it != canvas_by_rid_.end()) {
    ++epoch_;
    // renderer_canvas_cull.cpp:2566: the canvas's child items lose their parent.
    Canvas &canvas = canvases_.at(canvas_it->second);
    for (std::uint32_t child : canvas.state.items) {
      if (Item *orphan = items_.mut(child)) {
        orphan->state.parent = ParentRef();
        end_canvas_entry_mirroring(orphan);
        if (orphan->repeated) {
          repeat_mark(child);
        }
      }
    }
    canvas.state.items.clear();
    const std::uint32_t id = canvas.state.id;
    if (canvas2d_ >= 3) light_canvas_free(id);
    canvas_by_rid_.erase(canvas_it);
    // VS2: the engine removes a freed canvas from every viewport it was attached to.
    for (auto &entry : viewports_) {
      std::vector<ViewportCanvasRow> &rows = entry.second.entry.canvases;
      rows.erase(std::remove_if(rows.begin(), rows.end(),
                                [id](const ViewportCanvasRow &r) { return r.canvas == id; }),
                 rows.end());
    }
    if (id == kRootCanvasId) {
      // The root canvas stays in every snapshot (invariant `root-canvas`); it
      // only stops matching the freed RID.
      canvas.rid = 0;
    } else {
      canvases_.erase(id);
    }
    return;
  }
  const auto viewport_it = viewport_by_rid_.find(rid);
  if (viewport_it != viewport_by_rid_.end()) {
    // VS2: the entry leaves the table (removed_viewports on the next patch), its viewport texture
    // is retired in the same snapshot, children lose their parent.
    ++epoch_;
    free_viewport(viewport_it->second);
    forget_unknown(rid);
    return;
  }
  if (instance_scenario_.count(rid) != 0) {
    ++epoch_;
    instance_leave(rid);  // VS2: a freed instance leaves its scenario
    return;
  }
  if (scenario_instances_.count(rid) != 0) {
    // VS2: freeing a scenario takes every instance out of it (RendererSceneCull::free).
    ++epoch_;
    for (auto it = instance_scenario_.begin(); it != instance_scenario_.end();) {
      it = it->second == rid ? instance_scenario_.erase(it) : std::next(it);
    }
    scenario_instances_.erase(rid);
    scenario_moved(rid);
    return;
  }
  if (forget_unknown(rid)) {
    // A freed unknown RID is dropped silently; the known items
    // parented to it become orphans and are published again (under ids never shown before).
    ++epoch_;
    return;
  }
  if (untracked_items_.erase(rid) != 0) {
    ++epoch_;
    return;
  }
  if (Multimesh *mm = find_multimesh(rid)) {
    // PM1 (rule 2): version + 1, a `freed` tombstone while an add_multimesh names it.
    MultimeshCall ignored;
    multimesh_by_rid_.erase(rid);
    count_refs(*mm, false);
    mm->rid = 0;
    mm->freed = true;
    mm->buffer.reset();
    multimesh_moved(mm, &ignored);
    if (!multimesh_referenced(mm->id)) {
      note_multimesh(*mm, frame);
      multimeshes_.erase(mm->id);
    }
    return;
  }
  if (Particles *pt = find_particles(rid)) {
    retire_particles(pt, frame);  // PM5: as particles_free (the hook calls that directly)
    return;
  }
  const auto texture_it = texture_by_rid_.find(rid);
  if (texture_it != texture_by_rid_.end()) {
    // A texture a command still names becomes a `freed`
    // tombstone (version unchanged, payload released); otherwise its id
    // leaves the table.
    ++epoch_;
    const std::uint32_t id = texture_it->second;
    retire_texture(id);
    return;
  }
  const auto mesh_it = mesh_by_rid_.find(rid);
  if (mesh_it != mesh_by_rid_.end()) {
    // a mesh an add_mesh still names becomes a `freed` tombstone
    // (version unchanged, payloads released); otherwise its id leaves the table.
    ++epoch_;
    const std::uint32_t id = mesh_it->second.id;
    retire_mesh(id);
    return;
  }
  const auto shader_it = shader_by_rid_.find(rid);
  if (shader_it != shader_by_rid_.end()) {
    // G55d (D5; g3ms.cpp:2184-2198): freeing a shader sets every material naming it to no shader
    // (version + 1); no tombstone.
    ++epoch_;
    const std::uint32_t id = shader_it->second;
    for (auto &entry : materials_.unmarked()) {
      Material &material = entry.second;
      if (material.has_shader && material.shader == id) {
        materials_.mark(entry.first, &material);  // HC4b
        material.has_shader = false;
        material.shader = 0;
        ++material.version;
      }
    }
    shader_by_rid_.erase(shader_it);
    if (const Shader *shader = std::as_const(shaders_).find(id)) {
      count_refs(*shader, false);
    }
    shaders_.erase(id);
    return;
  }
  const auto material_it = material_by_rid_.find(rid);
  if (material_it != material_by_rid_.end()) {
    // G55d (D5; g3ms.cpp:2394-2411, rcc:61-67): freeing a material resets every item naming it.
    ++epoch_;
    const std::uint32_t id = material_it->second;
    std::vector<std::uint32_t> users;
    for (const auto &entry : items_.all()) {
      if (entry.second.state.has_material && entry.second.state.material == id) {
        users.push_back(entry.first);
      }
    }
    for (std::uint32_t user : users) {
      ItemState &state = items_.mut(user)->state;
      state.has_material = false;
      state.material = 0;
    }
    // PM5: an emitter whose process material it was now names an unknown material.
    for (auto &entry : particles_) {
      Particles &pt = entry.second;
      if (!pt.freed && pt.material_id == id) {
        pt.material_id = 0;
        pt.unknown_material = true;
        ParticlesCall ignored;
        particles_moved(&pt, &ignored);
      }
    }
    material_by_rid_.erase(material_it);
    if (const Material *material = std::as_const(materials_).find(id)) {
      count_refs(*material, false);
    }
    materials_.erase(id);
    return;
  }
  if (!recover_index_.empty() || !staged_recover_index_.empty()) erase_recover_locked(rid);
  ++stats_.free_unknown;  // anything else this mirror does not model
}

// --- viewport -------------------------------------------------------------------

void Mirror::viewport_attach_canvas(std::uint64_t viewport, std::uint64_t canvas,
                                    std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_attach_canvas";
  if (dropped(kOp, frame)) {
    return;
  }
  ViewportRec *vp = nullptr;
  const int where = handler_viewport(viewport, kOp, frame, &vp);
  if (where != 0 && where != 1) {
    if (canvas2d_ >= 3 && where == 2 && viewport != 0) {
      const auto known = canvas_by_rid_.find(canvas);
      if (known != canvas_by_rid_.end()) light_viewport_attach(viewport, known->second);
    }
    return;
  }
  const auto it = canvas_by_rid_.find(canvas);
  if (it == canvas_by_rid_.end()) {
    unknown(canvas, kOp, frame);
    return;
  }
  if (canvas2d_ >= 3) light_viewport_attach(viewport, it->second);
  if (vp != nullptr) {
    // RendererViewport::viewport_attach_canvas: refused when already attached; otherwise a new
    // CanvasData, stacking (0,0) and the identity transform.
    std::vector<ViewportCanvasRow> &rows = vp->entry.canvases;
    const auto at = std::lower_bound(
        rows.begin(), rows.end(), it->second,
        [](const ViewportCanvasRow &r, std::uint32_t id) { return r.canvas < id; });
    if (at == rows.end() || at->canvas != it->second) {
      ViewportCanvasRow row;
      row.canvas = it->second;
      rows.insert(at, row);
    }
    return;
  }
  Canvas &target = canvases_.at(it->second);
  target.state.attached = true;
  // render-stream.md "Canvases and items": viewport_attach_canvas resets the stacking to (0,0)
  // (rv.cpp:1265-1266). Since G6b a canvas attached to the root viewport is supported: no
  // extra-canvas entry.
  target.state.layer = 0;
  target.state.sublayer = 0;
}

void Mirror::viewport_remove_canvas(std::uint64_t viewport, std::uint64_t canvas,
                                    std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_remove_canvas";
  if (dropped(kOp, frame)) {
    return;
  }
  ViewportRec *vp = nullptr;
  const int where = handler_viewport(viewport, kOp, frame, &vp);
  if (where != 0 && where != 1) {
    if (canvas2d_ >= 3 && where == 2 && viewport != 0) {
      const auto known = canvas_by_rid_.find(canvas);
      if (known != canvas_by_rid_.end()) light_viewport_remove(viewport, known->second);
    }
    return;
  }
  const auto it = canvas_by_rid_.find(canvas);
  if (it == canvas_by_rid_.end()) {
    unknown(canvas, kOp, frame);
    return;
  }
  if (canvas2d_ >= 3) light_viewport_remove(viewport, it->second);
  if (vp != nullptr) {
    std::vector<ViewportCanvasRow> &rows = vp->entry.canvases;
    const std::uint32_t id = it->second;
    rows.erase(std::remove_if(rows.begin(), rows.end(),
                              [id](const ViewportCanvasRow &r) { return r.canvas == id; }),
               rows.end());
    return;
  }
  // Q3b: its items stay in the table (undrawn), as gate 0 keeps a detached canvas.
  canvases_.at(it->second).state.attached = false;
}

void Mirror::viewport_set_canvas_stacking(std::uint64_t viewport, std::uint64_t canvas,
                                          std::int32_t layer, std::int32_t sublayer,
                                          std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_canvas_stacking";
  if (dropped(kOp, frame)) {
    return;
  }
  ViewportRec *vp = nullptr;
  const int where = handler_viewport(viewport, kOp, frame, &vp);
  if (where != 0 && where != 1) {
    return;
  }
  const auto it = canvas_by_rid_.find(canvas);
  if (it == canvas_by_rid_.end()) {
    unknown(canvas, kOp, frame);
    return;
  }
  if (vp != nullptr) {
    for (ViewportCanvasRow &row : vp->entry.canvases) {
      if (row.canvas == it->second) {  // refused for a canvas not attached to this viewport
        row.layer = layer;
        row.sublayer = sublayer;
      }
    }
    return;
  }
  Canvas &target = canvases_.at(it->second);
  target.state.layer = layer;
  target.state.sublayer = sublayer;
}

void Mirror::viewport_set_global_canvas_transform(std::uint64_t viewport, const Xform &xform,
                                                  std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_global_canvas_transform";
  if (dropped(kOp, frame)) {
    return;
  }
  ViewportRec *vp = nullptr;
  const int where = handler_viewport(viewport, kOp, frame, &vp);
  if (where == 1) {
    vp->entry.global_xform = xform;
    return;
  }
  if (where != 0) {
    return;
  }
  global_current_ = xform;
}

void Mirror::canvas_set_item_mirroring(std::uint64_t canvas, std::uint64_t item, float x,
                                       float y, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (const Item *known = peek_item(item); known != nullptr) {
    // renderer_canvas_cull.cpp:515-528: only a direct child of that canvas.
    const auto found = canvas_by_rid_.find(canvas);
    if (found == canvas_by_rid_.end() || known->state.parent.kind != ParentKind::Canvas ||
        known->state.parent.id != found->second) {
      return;
    }
  }
  set_item_repeat(item, {x, y, 1}, true, "canvas_set_item_mirroring", frame);
}

void Mirror::canvas_set_item_repeat(std::uint64_t item, float x, float y, std::int32_t times,
                                    std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (times < 0) {
    return;  // ERR_FAIL_COND
  }
  set_item_repeat(item, {x, y, times}, false, "canvas_set_item_repeat", frame);
}

void Mirror::set_item_repeat(std::uint64_t rid, const repeat::Own &own, bool mirroring,
                             const char *op, std::uint64_t frame) {
  // A call that changes nothing moves no epoch: a ParallaxLayer sends its mirroring at every
  // scroll.
  const Item *known = peek_item(rid);
  if (!own.active() && (known == nullptr || !known->repeat.active())) {
    return;
  }
  if (known != nullptr && known->repeat.x == own.x && known->repeat.y == own.y &&
      known->repeat.times == own.times && known->repeat_mirroring == mirroring) {
    return;
  }
  if (dropped(op, frame)) {
    return;
  }
  Item *item = item_for(rid, op, frame);
  if (item == nullptr) {
    return;
  }
  repeat_sources_ -= item->repeat.active() ? 1 : 0;
  repeat_sources_ += own.active() ? 1 : 0;
  item->repeat = own.active() ? own : repeat::Own();
  item->repeat_mirroring = mirroring;
  repeat_mark(item->state.id);
}

bool Mirror::repeated_below_source(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const Item *item = peek_item(rid);
  // Where nothing is copied, a turn or scale below the source moves no copy.
  return !engine_profile().canvas_entry_mirroring && item != nullptr && item->repeated &&
         !item->repeat.active();
}

void Mirror::end_canvas_entry_mirroring(Item *item) {
  if (engine_profile().canvas_entry_mirroring && item->repeat.active() && item->repeat_mirroring) {
    --repeat_sources_;
    item->repeat = repeat::Own();
    item->repeat_mirroring = false;
  }
}

void Mirror::repeat_mark(std::uint32_t root) {
  std::vector<std::uint32_t> stack = {root};
  std::set<std::uint32_t> seen;  // parents can form a cycle
  while (!stack.empty()) {
    const std::uint32_t id = stack.back();
    stack.pop_back();
    const Item *item = items_.find(id);
    if (item == nullptr || !seen.insert(id).second) {
      continue;
    }
    const Item *parent = item->state.parent.kind == ParentKind::Item
                             ? items_.find(item->state.parent.id)
                             : nullptr;
    const bool now = item->repeat.active() || (parent != nullptr && parent->repeated);
    stack.insert(stack.end(), item->state.children.begin(), item->state.children.end());
    if (now || item->repeated) {
      items_.mut(id)->repeated = now;
    }
  }
}

void Mirror::canvas_set_parent(std::uint64_t canvas, std::uint64_t parent, std::uint64_t frame) {
  (void)canvas;
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_set_parent";
  if (dropped(kOp, frame)) {
    return;
  }
  if (parent != 0) {
    session_unsupported(kOp, UnsupportedReason::CanvasFollowViewport);  // sticky (Q3b)
  }
}

void Mirror::set_global_canvas_reference(const Xform &xform) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  global_reference_ = xform;
  global_current_ = xform;
}

void Mirror::set_snap_2d(bool transforms, bool vertices) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  snap_transforms_ = transforms;
  snap_vertices_ = vertices;
}

void Mirror::set_canvas2d(int on) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  canvas2d_ = on;
}

bool Mirror::canvas2d() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return canvas2d_;
}

void Mirror::set_root_view_start(std::uint32_t cull_mask, bool snap_transforms,
                                 bool snap_vertices) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  root_start_.canvas_cull_mask = cull_mask;
  root_start_.snap_2d_transforms = snap_transforms;
  root_start_.snap_2d_vertices = snap_vertices;
}

bool Mirror::set_root_clear_color(rs2::Color4 color) {
  bool finite = true;
  for (float &component : color) {
    if (!std::isfinite(component)) {
      component = 0.0f;
      finite = false;
    }
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (std::memcmp(color.data(), root_start_.clear_color.data(), sizeof(float) * color.size()) != 0) {
    ++epoch_;
    root_start_.clear_color = color;
  }
  return finite;
}

rs2::RootView Mirror::root_view() {
  std::lock_guard<std::mutex> lock(mutex_);
  return root_view_locked();
}

rs2::RootView Mirror::root_view_locked() const {
  rs2::RootView view = root_start_;
  const auto found = root_calls_.find(root_viewport_rid_);
  if (root_viewport_rid_ != 0 && found != root_calls_.end()) {
    const RootCalls &calls = found->second;
    view.canvas_cull_mask = calls.cull_mask.value_or(view.canvas_cull_mask);
    view.snap_2d_transforms = calls.snap_transforms.value_or(view.snap_2d_transforms);
    view.snap_2d_vertices = calls.snap_vertices.value_or(view.snap_2d_vertices);
  }
  return view;
}

template <typename Value>
void Mirror::note_root_call(std::uint64_t viewport, std::optional<Value> RootCalls::*field,
                            Value value) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::optional<Value> &recorded = root_calls_[viewport].*field;
  if (recorded == value) {
    return;
  }
  recorded = value;
  if (viewport == root_viewport_rid_) {
    ++epoch_;
  }
}

void Mirror::note_viewport_cull_mask(std::uint64_t viewport, std::uint32_t mask) {
  note_root_call(viewport, &RootCalls::cull_mask, mask);
}

void Mirror::note_viewport_snap_transforms(std::uint64_t viewport, bool on) {
  note_root_call(viewport, &RootCalls::snap_transforms, on);
}

void Mirror::note_viewport_snap_vertices(std::uint64_t viewport, bool on) {
  note_root_call(viewport, &RootCalls::snap_vertices, on);
}

void Mirror::global_shader_call(const GlobalShaderRecord &record) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++global_shader_calls_;
  globals_.apply(record);
  globals_dirty_ = true;
}

bool Mirror::state_project_globals(const std::vector<GlobalsTable::Declaration> &declared) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!globals_.state_project(declared)) return false;
  globals_dirty_ = true;
  return true;
}

void Mirror::service_globals() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (canvas2d_) publish_globals();
}

std::vector<std::uint64_t> Mirror::global_sampler_textures() {
  std::lock_guard<std::mutex> lock(mutex_);
  return globals_.sampler_textures();
}

std::uint64_t Mirror::global_shader_call_count() {
  std::lock_guard<std::mutex> lock(mutex_);
  return global_shader_calls_;
}

std::optional<GlobalWire> Mirror::global_shader_value(const std::string &name) {
  std::lock_guard<std::mutex> lock(mutex_);
  return globals_.value(name);
}

void Mirror::forget_freed_rid(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (root_calls_.erase(rid) != 0 && rid == root_viewport_rid_) {
    ++epoch_;
  }
  global_texture_gone(rid);
}

void Mirror::viewport_set_canvas_transform(std::uint64_t viewport, std::uint64_t canvas,
                                           const Xform &xform, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_canvas_transform";
  if (dropped(kOp, frame)) {
    return;
  }
  ViewportRec *vp = nullptr;
  const int where = handler_viewport(viewport, kOp, frame, &vp);
  if (where != 0 && where != 1) {
    return;
  }
  const auto it = canvas_by_rid_.find(canvas);
  if (it == canvas_by_rid_.end()) {
    unknown(canvas, kOp, frame);
    return;
  }
  if (vp != nullptr) {
    for (ViewportCanvasRow &row : vp->entry.canvases) {
      if (row.canvas == it->second) {  // refused for a canvas not attached to this viewport
        row.xform = xform;
      }
    }
    return;
  }
  canvases_.at(it->second).state.xform = xform;
}

// --- canvas items -----------------------------------------------------------------

void Mirror::set_parent(std::uint64_t item_rid, std::uint64_t parent_rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_item_set_parent";
  if (dropped(kOp, frame)) {
    return;
  }
  Item *item = item_for(item_rid, kOp, frame);
  if (item == nullptr) {
    return;
  }
  const bool was_withheld = skip_unknown() && is_withheld(*item);
  ParentRef parent;
  std::uint64_t unknown_parent = 0;
  if (parent_rid != 0) {
    Target target;
    if (!find_target(parent_rid, &target)) {
      if (untracked_items_.count(parent_rid) != 0) {
        ++stats_.ignored_untracked;
        return;
      }
      unknown(parent_rid, kOp, frame);
      if (!skip_unknown()) {
        return;
      }
      // The link is kept, so the item (and its subtree) is
      // withheld until it is reparented to something known or the unknown RID is freed.
      unknown_parent = parent_rid;
    } else {
      parent.kind = target.kind == Kind::Canvas ? ParentKind::Canvas : ParentKind::Item;
      parent.id = target.id;
    }
  }
  // renderer_canvas_cull.cpp:569-598: remove from the old parent's list, then
  // append to the new one -- even when the parent is unchanged.
  detach(item);
  end_canvas_entry_mirroring(item);  // every reparent, to the same canvas too
  if (unknown_parent != 0) {
    item->unknown_parent = unknown_parent;
  } else if (parent.kind != ParentKind::None) {
    std::vector<std::uint32_t> *list = children_of(parent.kind, parent.id);
    if (list != nullptr) {
      list->push_back(item->state.id);
      item->state.parent = parent;
    }
  }
  if (item->repeated || repeat_sources_ != 0) {
    repeat_mark(item->state.id);
  }
  if (skip_unknown() && !was_withheld && is_withheld(*item)) {
    rekey_subtree(item->state.id);  // invalidates `item`
  }
}

void Mirror::set_transform(std::uint64_t rid, const Xform &xform, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_transform", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_transform", frame)) {
    // Below a repeating source a new basis moves the copies, this item's and its children's.
    const bool turned = item->repeated && !item->repeat.active() &&
                        repeat::basis_of(item->state.xform) != repeat::basis_of(xform);
    item->state.xform = xform;
    if (turned) {
      repeat_mark(item->state.id);
    }
  }
}

void Mirror::set_modulate(std::uint64_t rid, const Color4 &color, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_modulate", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_modulate", frame)) {
    item->state.modulate = color;
  }
}

void Mirror::set_self_modulate(std::uint64_t rid, const Color4 &color, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_self_modulate", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_self_modulate", frame)) {
    item->state.self_modulate = color;
  }
}

void Mirror::set_visible(std::uint64_t rid, bool visible, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_visible", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_visible", frame)) {
    item->state.visible = visible;
  }
}

void Mirror::set_clip(std::uint64_t rid, bool clip, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_clip", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_clip", frame)) {
    item->state.clip = clip;
  }
}

void Mirror::set_custom_rect(std::uint64_t rid, bool enabled, const Rect4 &rect,
                             std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_custom_rect", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_custom_rect", frame)) {
    item->state.custom_rect = enabled;
    item->state.custom_rect_rect = rect;
  }
}

void Mirror::set_visibility_layer(std::uint64_t rid, std::uint32_t layer, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_visibility_layer", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_visibility_layer", frame)) {
    item->state.visibility_layer = layer;
  }
}

void Mirror::set_z_index(std::uint64_t rid, std::int32_t z, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_z_index", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_z_index", frame)) {
    item->state.z_index = z;
  }
}

void Mirror::set_draw_index(std::uint64_t rid, std::int32_t index, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_draw_index", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_draw_index", frame)) {
    item->state.draw_index = index;
  }
}

void Mirror::set_z_relative(std::uint64_t rid, bool relative, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_z_as_relative_to_parent", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_z_as_relative_to_parent", frame)) {
    item->state.z_relative = relative;
  }
}

void Mirror::set_behind(std::uint64_t rid, bool behind, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_draw_behind_parent", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_draw_behind_parent", frame)) {
    item->state.behind = behind;
  }
}

void Mirror::set_skeleton_grids(skeleton::Grids grids) {
  std::lock_guard<std::mutex> lock(mutex_);
  skeleton_grids_ = grids;
}

void Mirror::skeleton_create(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (canvas2d_ < 2 || !rid) return;
  skeletons_[rid].id = next_skeleton_id_++;
}

namespace {
bool nonfinite_transform(const float *value) {
  return std::any_of(value, value + 6, [](float f) { return !std::isfinite(f); });
}
}  // namespace

void Mirror::Skeleton::write(std::size_t index, const float *value) {
  float *current = pose.data() + index * 6;
  if (nonfinite && nonfinite_transform(current)) --nonfinite;
  if (nonfinite_transform(value)) ++nonfinite;
  std::copy_n(value, 6, current);
}

void Mirror::resolve_skeleton(Item &item) {
  const auto it = skeletons_.find(item.skeleton_rid);
  const bool known = it != skeletons_.end() && it->second.publishable();
  item.unsupported_skeleton = item.skeleton_rid && !known;
  item.state.skeleton = known ? it->second.id : 0;
}

void Mirror::update_skeleton_items(std::uint64_t rid, bool freed) {
  for (const auto &[id, item] : items_.all()) {
    if (item.skeleton_rid != rid) continue;
    auto *held = items_.mut(id);
    if (freed) held->skeleton_rid = 0;
    resolve_skeleton(*held);
  }
}

void Mirror::skeleton_allocate(std::uint64_t rid, int count, bool two_d) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = skeletons_.find(rid);
  if (it == skeletons_.end() || count < 0) return;
  auto &s = it->second;
  const std::size_t size = 6 + 6 * static_cast<std::size_t>(two_d ? count : 0);
  if (s.two_d == two_d && s.pose.size() == size) return;
  ++epoch_;
  // Reallocation preserves the base, but clears every bone, including the common prefix.
  const bool was_publishable = s.publishable();
  s.pose.resize(6);
  s.pose.resize(size);
  s.nonfinite = nonfinite_transform(s.pose.data()) ? 1 : 0;
  s.two_d = two_d;
  if (s.publishable() != was_publishable) update_skeleton_items(rid, false);
}

void Mirror::skeleton_base(std::uint64_t rid, const float *value) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = skeletons_.find(rid);
  if (it == skeletons_.end() || !it->second.two_d) return;
  auto &s = it->second;
  const bool was_publishable = s.publishable();
  s.write(0, value);
  if (s.publishable() != was_publishable) update_skeleton_items(rid, false);
  ++epoch_;
}

void Mirror::skeleton_bones(std::uint64_t rid, const std::int32_t *bones, const float *values,
                            std::size_t count) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = skeletons_.find(rid);
  if (it == skeletons_.end() || !it->second.two_d) return;
  auto &s = it->second;
  const bool was_publishable = s.publishable();
  for (std::size_t i = 0; i < count; ++i) {
    if (bones[i] < 0 || static_cast<std::size_t>(bones[i]) >= s.pose.size() / 6 - 1) continue;
    s.write(1 + static_cast<std::size_t>(bones[i]), values + i * 6);
  }
  if (s.publishable() != was_publishable) update_skeleton_items(rid, false);
  ++epoch_;
}

std::vector<float> Mirror::skeleton_pose(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = skeletons_.find(rid);
  if (it == skeletons_.end() || !it->second.two_d) return {};
  return it->second.pose;
}

void Mirror::attach_skeleton(std::uint64_t rid, std::uint64_t skeleton, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_attach_skeleton", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_attach_skeleton", frame)) {
    item->skeleton_rid = skeleton;
    resolve_skeleton(*item);
  }
}

void Mirror::clear(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_clear", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_clear", frame)) {
    // Gate 3: the engine's Item::clear() also resets the clip flag
    // (servers/rendering/renderer_canvas_render.h:455) but keeps custom_rect, so a Control's net
    // clip after a redraw is the set_clip that follows the clear, and a raw item that clears
    // without re-asserting it stops clipping.
    ++item->command_generation;
    SharedVector<Command> &commands = item->state.commands;
    count_refs(commands, false);
    SharedVector<Command> spare;
    if (!commands.empty() && !commands.reusable()) {
      spare = command_pool_.take(commands.size());
    }
    commands.clear_for_rerecord(&spare);
    item->state.clip = false;
    ++item->state.content_version;
  }
}

std::size_t Mirror::retained_storage_bytes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return command_pool_.retained_bytes() + digest_scratch_.bytes();
}

void Mirror::add_rect(std::uint64_t rid, const Rect4 &rect, const Color4 &color, bool antialiased,
                      std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_add_rect", frame)) {
    return;
  }
  Item *item = item_for(rid, "canvas_item_add_rect", frame);
  if (item == nullptr) {
    return;
  }
  // HC6: built in place in the item's list (nothing between the lookup and the push has a side
  // effect, so the capacity check may come first).
  if (Command *command = emplace_command(item, frame)) {
    command->kind = CommandKind::AddRect;
    command->antialiased = antialiased;
    command->rect = rect;
    command->color = color;
  }
}

void Mirror::add_unsupported(std::uint64_t rid, const char *op, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped(op, frame)) {
    return;
  }
  Item *item = item_for(rid, op, frame);
  if (item == nullptr) {
    return;
  }
  Command command;
  command.kind = CommandKind::Unsupported;
  command.name = op;
  command.unsupported_reason = UnsupportedCmdReason::UnsupportedOp;
  push_command(item, std::move(command), frame);
}

// HC6: by reference, so the command moves once (into the list), not twice.
void Mirror::push_command(Item *item, Command &&command, std::uint64_t frame) {
  if (!command_room(item, frame)) {
    return;
  }
  count_refs(command, true);
  item->state.commands.push_back(std::move(command));
  ++item->state.content_version;
}

Command *Mirror::emplace_command(Item *item, std::uint64_t frame) {
  if (!command_room(item, frame)) {
    return nullptr;
  }
  ++item->state.content_version;
  return &item->state.commands.emplace_back();
}

bool Mirror::command_room(Item *item, std::uint64_t frame) {
  if (item->state.commands.size() < max_commands_) {
    return true;
  }
  ++stats_.dropped_capacity;
  fail(FailureReason::MirrorCapacity, "commands > " + u64(max_commands_) +
                                          " item=" + u64(item->state.id) + " frame=" + u64(frame));
  return false;
}

void Mirror::set_multimesh(const MultimeshOptions &options) {
  std::lock_guard<std::mutex> lock(mutex_);
  mm_options_ = options;
  pub_valid_ = false;  // HC4a: digests and flags depend on it; rebuild
}

void Mirror::set_particles(const ParticlesOptions &options) {
  std::lock_guard<std::mutex> lock(mutex_);
  pt_options_ = options;
  pub_valid_ = false;  // HC4a: digests and flags depend on it; rebuild
}

void Mirror::set_shader_policy(ShaderPolicy policy) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  shader_policy_ = policy;
  pub_valid_ = false;  // HC4b: every shader entry depends on it; rebuild
}

void Mirror::set_perturb_shader(std::uint64_t from_frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  perturb_shader_frame_ = from_frame;
}

// --- process-wide mirror ----------------------------------------------------------

namespace {

std::atomic<bool> g_enabled{false};

}  // namespace

// LS3: one heap instance, replaced at each disarm (mirror_release) so a re-arm starts from a
// mirror that never held anything. Replaced only on the main thread while disabled, after the
// hooks' order lock has quiesced every off-main writer; every reader checks mirror_enabled()
// first or runs on the main thread.
Mirror *g_mirror = nullptr;

Mirror &mirror_instance() {
  if (g_mirror == nullptr) g_mirror = new Mirror(Mirror::ProcessWide{});
  return *g_mirror;
}

void mirror_release() {
  Mirror *old = g_mirror;
  g_mirror = new Mirror(Mirror::ProcessWide{});
  delete old;
}

void mirror_enable(bool enabled) {
  // Pairs with OffmainGuard admission and the seq_cst counter poll.
  // kMirrorStreaming implies g_enabled: set after the enable and its reset, cleared before the
  // disable (rs_texture_release.h).
  texture_release_mirror_edge(enabled, [enabled] {
    const bool was = g_enabled.exchange(enabled, std::memory_order_seq_cst);
    if (enabled && !was) {
      mirror_instance().reset();
    }
  });
}

// Pairs post-increment admission reads with disarm's seq_cst flag clear and counter poll.
bool mirror_enabled() { return g_enabled.load(std::memory_order_seq_cst); }

void mirror_set_root(std::uint64_t viewport_rid, std::uint64_t canvas_rid, const Xform &xform) {
  mirror_instance().set_root(viewport_rid, canvas_rid, xform);
}

void mirror_fail_root_query(const std::string &detail) {
  mirror_instance().fail_root_query(detail);
}

void mirror_fail_root_size_enforce(const std::string &detail) {
  mirror_instance().fail_root_size_enforce(detail);
}

void mirror_set_degenerate_host_size(bool on) { mirror_instance().set_degenerate_host_size(on); }
void mirror_set_canvas_texture_headless(bool on) {
  mirror_instance().set_canvas_texture_headless(on);
}

void mirror_set_unknown_item_policy(UnknownItemPolicy policy) {
  mirror_instance().set_unknown_item_policy(policy);
}

void mirror_set_caps(std::size_t max_items, std::size_t max_commands) {
  mirror_instance().set_caps(max_items, max_commands);
}

void mirror_set_drop_frame(std::uint64_t frame) { mirror_instance().set_drop_frame(frame); }

void mirror_set_omit_op(const std::string &op, std::uint64_t from_frame) {
  mirror_instance().set_omit_op(op, from_frame);
}

void mirror_set_perturb_vertex(std::uint64_t from_frame) {
  mirror_instance().set_perturb_vertex(from_frame);
}

void mirror_set_payload_readers(bool hash_log, bool serving) {
  mirror_instance().set_dynamic_hash_readers(hash_log, serving);
}

void mirror_set_perturb_shader(std::uint64_t from_frame) {
  mirror_instance().set_perturb_shader(from_frame);
}

void mirror_set_shader_policy(ShaderPolicy policy) { mirror_instance().set_shader_policy(policy); }
void mirror_set_particles(const Mirror::ParticlesOptions &options) {
  mirror_instance().set_particles(options);
  mirror_instance().set_ppm_queue(options.enabled);
}
void mirror_set_multimesh(const Mirror::MultimeshOptions &options) {
  mirror_instance().set_multimesh(options);
}

void mirror_set_perturb_glyph(std::uint64_t from_frame) {
  mirror_instance().set_perturb_glyph(from_frame);
}

std::uint64_t mirror_epoch() { return mirror_instance().epoch(); }

Captured mirror_snapshot(std::uint64_t seq, std::uint64_t frame, bool retain_once_pending,
                         bool private_once, Mirror::OnceIds *once_ids) {
  return mirror_instance().snapshot(seq, frame, retain_once_pending, private_once, once_ids);
}

MirrorStats mirror_stats() { return mirror_instance().stats(); }

}  // namespace rs
}  // namespace grc
