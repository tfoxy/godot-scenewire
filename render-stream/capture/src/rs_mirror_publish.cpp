#include "rs_mirror.h"

#include "engine_profile.h"
#include "rs_command_digest.h"
#include "rs_command_method.h"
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

// --- publication ----------------------------------------------------------------

namespace {

// HC2 sabotage `rerecord-stale` (V11Options): a re-record counts as identical when its commands
// have the published list's kinds, so a list that differs in one float keeps the stale list.
bool same_command_kinds(const std::vector<Command> &a, const std::vector<Command> &b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (a[i].kind != b[i].kind) {
      return false;
    }
  }
  return true;
}

}  // namespace

void Mirror::find_ties(const std::vector<std::uint32_t> &children,
                       std::vector<UnsupportedRef> *out) const {
  // group the container's children by
  // draw_index; a group with at least two *drawing* members (non-empty
  // commands or non-empty children) gets exactly one entry, at the smallest
  // drawing id. The engine's order among equal indices depends on its sort
  // history, which a receiver cannot reproduce.
  if (children.size() < 2) {
    return;  // P3-CAP: a tie needs two members
  }
  // P3-CAP: (draw_index, id) of the drawing children, sorted: a run of one index is a group, its
  // first id the smallest -- the entries a std::map<index, (count, min id)> gave, in index order.
  std::vector<std::pair<std::int32_t, std::uint32_t>> drawing;
  drawing.reserve(children.size());
  for (std::uint32_t child : children) {
    const Item *found = items_.find(child);
    if (found == nullptr) {
      continue;
    }
    const ItemState &state = found->state;
    if (state.commands.empty() && state.children.empty()) {
      continue;  // not drawing
    }
    drawing.emplace_back(state.draw_index, state.id);
  }
  std::sort(drawing.begin(), drawing.end());
  for (std::size_t i = 0; i < drawing.size();) {
    std::size_t end = i + 1;
    while (end < drawing.size() && drawing[end].first == drawing[i].first) {
      ++end;
    }
    if (end - i >= 2) {
      UnsupportedRef ref;
      ref.op = "canvas_item_set_draw_index";
      ref.has_item = true;
      ref.item = drawing[i].second;
      ref.reason = UnsupportedReason::DrawIndexTie;
      out->push_back(std::move(ref));
    }
    i = end;
  }
}

// --- the persistent published item and canvas state ---------------

namespace {

bool refs_equal(const std::vector<UnsupportedRef> &a, const std::vector<UnsupportedRef> &b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (a[i].op != b[i].op || a[i].has_item != b[i].has_item || a[i].item != b[i].item ||
        a[i].reason != b[i].reason) {
      return false;
    }
  }
  return true;
}

// The item-level order (render-stream.md "Unsupported operations"): item id, then op,
// then reason (byte order).
bool item_level_before(const UnsupportedRef &a, const UnsupportedRef &b) {
  if (a.item != b.item) {
    return a.item < b.item;
  }
  if (a.op != b.op) {
    return a.op < b.op;
  }
  return std::string(to_wire(a.reason)) < std::string(to_wire(b.reason));
}

UnsupportedRef tie_entry(std::uint32_t item) {
  UnsupportedRef ref;
  ref.op = "canvas_item_set_draw_index";
  ref.has_item = true;
  ref.item = item;
  ref.reason = UnsupportedReason::DrawIndexTie;
  return ref;
}

}  // namespace

void Mirror::set_hc_shadow(bool on) {
  std::lock_guard<std::mutex> lock(mutex_);
  hc_shadow_ = on;
  hc_shadow_failure_.clear();
  hc_shadow_have_prev_ = false;
  hc_shadow_prev_ = Snapshot();
  hc_shadow_prev_full_ = Snapshot();
  hc_shadow_prev_captured_ = Captured();
}

std::string Mirror::hc_shadow_failure() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return hc_shadow_failure_;
}

bool Mirror::hc_shadow_enabled() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return hc_shadow_;
}

std::string Mirror::hc_sabotage() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return items_.skip_dirty_      ? "hc-skip-dirty"
         : hc_stale_derived_      ? "hc-stale-derived"
         : textures_.skip_dirty_  ? "hc-skip-dirty-texture"
                                  : "";
}

std::string Mirror::reference_count_difference() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return reference_difference();
}

// Written out over the tables instead of through count_refs, so an error there shows as well.
std::string Mirror::reference_difference() const {
  std::map<std::uint32_t, std::uint32_t> textures, meshes, multimeshes, particles;
  for (const auto &entry : items_.all()) {
    for (const Command &command : entry.second.state.commands) {
      if (names_texture(command) && command.has_tex) ++textures[command.tex];
      if (command.kind == CommandKind::AddMesh) ++meshes[command.mesh];
      if (command.kind == CommandKind::AddMultimesh) ++multimeshes[command.multimesh];
      if (command.kind == CommandKind::AddParticles) ++particles[command.particles];
    }
    for (const auto &param : entry.second.instance_params) {
      if (param.second.has_tex) ++textures[param.second.tex];
    }
  }
  for (const auto &entry : lights_) {
    if (entry.second.entry.texture != 0) ++textures[entry.second.entry.texture];
  }
  for (const auto &entry : materials_) {
    for (const auto &param : entry.second.params) {
      if (param.second.ok && param.second.param.has_tex) ++textures[param.second.param.tex];
    }
  }
  for (const auto &entry : shaders_) {
    for (const auto &ref : entry.second.default_textures) ++textures[ref.second];
  }
  for (const auto &entry : textures_) {
    const Texture &texture = entry.second;
    if (texture.kind == TextureKind::Canvas && texture.has_diffuse) ++textures[texture.diffuse_id];
    if (texture.kind == TextureKind::Proxy && texture.status != TextureStatus::Freed &&
        texture.has_target) {
      ++textures[texture.target_id];
    }
  }
  for (const auto &entry : multimeshes_) {
    const Multimesh &mm = entry.second;
    if (!mm.freed && !mm.unknown_mesh && mm.mesh_id != 0) ++meshes[mm.mesh_id];
  }
  for (const auto &entry : particles_) {
    const Particles &pt = entry.second;
    for (std::size_t k = 0; !pt.freed && k < pt.pass_ids.size(); ++k) {
      if (!pt.pass_unknown[k] && pt.pass_ids[k] != 0) ++meshes[pt.pass_ids[k]];
    }
    if (!pt.freed && !pt.unknown_sub && pt.sub_id != 0) ++particles[pt.sub_id];
  }
  const auto differs = [](const char *what, const RefCounts &held,
                          const std::map<std::uint32_t, std::uint32_t> &want) -> std::string {
    const std::size_t end = std::max<std::size_t>(
        held.holders.size(), want.empty() ? 0 : static_cast<std::size_t>(want.rbegin()->first) + 1);
    for (std::size_t id = 0; id < end; ++id) {
      const std::uint32_t have = id < held.holders.size() ? held.holders[id] : 0;
      const auto it = want.find(static_cast<std::uint32_t>(id));
      const std::uint32_t expected = it != want.end() ? it->second : 0;
      if (have != expected) {
        return std::string("references: ") + what + " " + u64(id) + " counts " + u64(have) +
               " holders, the full scan " + u64(expected);
      }
    }
    return std::string();
  };
  std::string diff = differs("texture", refs_.textures, textures);
  if (diff.empty()) diff = differs("mesh", refs_.meshes, meshes);
  if (diff.empty()) diff = differs("multimesh", refs_.multimeshes, multimeshes);
  if (diff.empty()) diff = differs("particles", refs_.particles, particles);
  return diff;
}

void Mirror::shadow_references() const {
  if (!hc_shadow_) {
    return;
  }
  const std::string diff = reference_difference();
  if (!diff.empty()) {
    g_hc_shadow_mismatches.fetch_add(1);
    log_line("hc-shadow-mismatch: " + diff);
  }
}

void Mirror::set_default_hc_shadow(bool on) { g_default_hc_shadow.store(on); }

std::uint64_t Mirror::hc_shadow_mismatches_total() { return g_hc_shadow_mismatches.load(); }

void Mirror::set_inline_max(std::uint64_t inline_max_bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (inline_max_ != inline_max_bytes) {
    inline_max_ = inline_max_bytes;
    pub_valid_ = false;  // HC4b: the inline counts depend on it; rebuild
  }
}

void Mirror::set_hc_sabotage_texture(bool skip_dirty_texture) {
  std::lock_guard<std::mutex> lock(mutex_);
  textures_.skip_dirty_ = skip_dirty_texture;
  textures_.skip_id_ = 0;
}

void Mirror::set_hc_sabotage(bool skip_dirty, bool stale_derived) {
  std::lock_guard<std::mutex> lock(mutex_);
  items_.skip_dirty_ = skip_dirty;
  hc_stale_derived_ = stale_derived;
  hc_stale_derived_used_ = false;
}

bool Mirror::texture_entry_unsupported(std::uint32_t id) const {
  // render-stream.md "Unsupported operations": the command's own tex is unsupported (or
  // G8kf delivery-pending), or (G2d) it names a canvas entry whose diffuse is. VS2
  // (render-stream.md "Non-root viewports"): each reference reads through an `ok` proxy, once.
  const std::uint32_t tid = read_through(id);
  const auto texture = textures_.all().find(tid);
  if (texture == textures_.all().end()) {
    return false;
  }
  if (texture->second.status == TextureStatus::Unsupported || pending_ids_.count(tid) != 0) {
    return true;
  }
  if (texture->second.kind == TextureKind::Canvas && texture->second.has_diffuse) {
    const std::uint32_t did = read_through(texture->second.diffuse_id);
    const auto diffuse = textures_.all().find(did);
    return diffuse != textures_.all().end() &&
           (diffuse->second.status == TextureStatus::Unsupported || pending_ids_.count(did) != 0);
  }
  return false;
}

void Mirror::own_entries(const Item &item, std::map<std::uint32_t, bool> *memo,
                         std::vector<UnsupportedRef> *out) const {
  // One entry per distinct (op, reason) pair of the item: an unsupported command's name and
  // reason, a texture draw naming an unsupported texture (unsupported-texture), an unsupported
  // mesh, multimesh or emitter, a material (unsupported-state, unknown-material,
  // unsupported-material), a param-type instance parameter, a skeleton.
  const std::size_t begin = out->size();
  const ItemState &state = item.state;
  const auto add = [out, begin, &state](const std::string &op, UnsupportedReason reason) {
    for (std::size_t i = begin; i < out->size(); ++i) {
      const UnsupportedRef &ref = (*out)[i];
      if (ref.has_item && ref.item == state.id && ref.op == op && ref.reason == reason) {
        return;
      }
    }
    UnsupportedRef ref;
    ref.op = op;
    ref.has_item = true;
    ref.item = state.id;
    ref.reason = reason;
    out->push_back(std::move(ref));
  };
  for (const Command &command : state.commands) {
    if (command.kind == CommandKind::Unsupported) {
      UnsupportedReason reason = UnsupportedReason::UnsupportedOp;
      if (command.unsupported_reason == UnsupportedCmdReason::UnknownTexture) {
        reason = UnsupportedReason::UnknownTexture;
      } else if (command.unsupported_reason == UnsupportedCmdReason::CanvasTextureHeadless) {
        reason = UnsupportedReason::CanvasTextureHeadless;
      } else if (command.unsupported_reason == UnsupportedCmdReason::SkinnedGeometry) {
        reason = UnsupportedReason::SkinnedGeometry;  // D16
      } else if (command.unsupported_reason == UnsupportedCmdReason::UnknownMesh) {
        reason = UnsupportedReason::UnknownMesh;
      } else if (command.unsupported_reason == UnsupportedCmdReason::UnknownMultimesh) {
        reason = UnsupportedReason::UnknownMultimesh;  // PM1 rule 7
      } else if (command.unsupported_reason == UnsupportedCmdReason::UnknownParticles) {
        reason = UnsupportedReason::UnknownParticles;  // PM5 "The command"
      }
      add(command.name, reason);
    } else if (names_texture(command) && command.has_tex) {
      if (texture_entry_unsupported(command.tex)) {
        add(rs_method_name(command.kind), UnsupportedReason::UnsupportedTexture);
      }
    }
    if (command.kind == CommandKind::AddMesh) {
      // render-stream.md "Draw commands": an add_mesh naming an `unsupported` mesh entry.
      const auto mesh = meshes_.all().find(command.mesh);
      if (mesh != meshes_.all().end() && mesh->second.status == MeshStatus::Unsupported) {
        add("canvas_item_add_mesh", UnsupportedReason::UnsupportedMesh);
      }
    } else if (command.kind == CommandKind::AddMultimesh) {
      // PM1 rule 7: an add_multimesh naming an `unsupported` multimesh entry (a tombstone is
      // not unsupported).
      const auto mm = multimeshes_.find(command.multimesh);
      if (mm != multimeshes_.end() &&
          wire_multimesh(mm->second).status == MultimeshStatus::Unsupported) {
        add("canvas_item_add_multimesh", UnsupportedReason::UnsupportedMultimesh);
      }
    } else if (command.kind == CommandKind::AddParticles) {
      // PM5: an add_particles naming an `unsupported` emitter (a tombstone adds none).
      const auto pt = particles_.find(command.particles);
      if (pt != particles_.end() &&
          wire_particles(pt->second, false).status == ParticlesStatus::Unsupported) {
        add("canvas_item_add_particles", UnsupportedReason::UnsupportedParticles);
      }
    }
  }
  // G55d (render-stream.md "Unsupported operations"): under canvas_item_set_material an unknown
  // material RID and an unsupported effective material (D9) are separate reasons. An item with an
  // unknown material has both while it uses a parent's unsupported one: decoders require the
  // second from the resolved state. One canvas_item_set_instance_shader_parameter param-type entry.
  if (item.unknown_material) {
    add("canvas_item_set_material", UnsupportedReason::UnknownMaterial);
  }
  const std::uint32_t effective = effective_material(item);
  if (effective != 0) {
    // P3-CAP: once per material per snapshot (nothing it reads changes under the lock).
    auto verdict = memo->find(effective);
    if (verdict == memo->end()) {
      verdict = memo->emplace(effective, material_unsupported(effective)).first;
    }
    if (verdict->second) {
      add("canvas_item_set_material", UnsupportedReason::UnsupportedMaterial);
    }
  }
  if (!item.instance_param_unsupported.empty()) {
    add("canvas_item_set_instance_shader_parameter", UnsupportedReason::ParamType);
  }
  if (item.unsupported_skeleton) {
    add("canvas_item_attach_skeleton", UnsupportedReason::UnsupportedState);
  }
}

void Mirror::refresh_cv(Item *item) {
  if (v11_.cv_churn) {
    return;
  }
  // The stable content_version, recomputed only when the item recorded something since
  // (its counter moved). A re-record equal to the published list
  // is not a change -- it publishes that very list (shared with the snapshots that hold it) and
  // keeps its digest, with no encode and no SHA-256.
  Item &held = *item;
  if (held.cv_digest_set && held.cv_digest_of == held.state.content_version) {
    return;
  }
  const SharedVector<Command> &now = held.state.commands;
  const bool same =
      held.cv_digest_set &&
      (now.shares(held.cv_commands) ||
       (v11_.rerecord_stale ? same_command_kinds(now.vector(), held.cv_commands.vector())
                            : command_lists_equal_bits(now.vector(), held.cv_commands.vector())));
  if (same) {
    if (!now.shares(held.cv_commands)) {
      if (v11_.rerecord_stale) {
        // Only the kinds are known to match: the published list may name other resources.
        count_refs(now, false);
        count_refs(held.cv_commands, true);
      }
      command_pool_.put(std::move(held.state.commands), true);
    }
    held.state.commands = held.cv_commands;
    ++stats_.cv_rerecords_kept;
  } else {
    held.cv_digest = command_list_digest(now.vector(), &digest_scratch_);
    command_pool_.put(std::move(held.cv_commands), false);  // snapshots may still hold it
    held.cv_commands = now;
    ++stats_.cv_digests;
  }
  held.cv_digest_of = held.state.content_version;
  held.cv_digest_set = true;
}

repeat::Plan Mirror::repeat_plan(const Item &item) const {
  repeat::Plan plan;
  plan.draws_empty = item.state.copy_to_backbuffer ||
                     item.state.canvas_group.mode != rs2::CanvasGroupMode::Disabled;
  // An item with the identity transform is drawn without its ancestors', so the source's basis does
  // not cancel for it. Its children still get the composed transform (_cull_canvas_item), so one
  // between changes nothing below it. The source's own becomes the camera's, for all it repeats.
  plan.refused = item.state.copy_to_backbuffer || item.state.use_identity_transform;
  const Item *at = &item;
  bool below = true;  // still looking for the source
  // Parents can form a cycle: no chain is longer than the table.
  for (std::size_t hops = 0; at != nullptr && hops <= items_.size(); ++hops) {
    if (at->state.canvas_group.mode != rs2::CanvasGroupMode::Disabled) {
      plan.refused = true;  // the item has a canvas group or is inside one
    }
    if (below) {
      if (at->repeat.active()) {
        plan.refused = plan.refused || at->state.use_identity_transform;
        plan.own = at->repeat;
        plan.mirroring = at->repeat_mirroring;
        plan.refused = plan.refused || engine_profile().canvas_entry_mirroring;
        below = false;
      } else {
        plan.basis = repeat::compose(repeat::basis_of(at->state.xform), plan.basis);
      }
    }
    at = at->state.parent.kind == ParentKind::Item ? items_.find(at->state.parent.id) : nullptr;
  }
  return plan;
}

void Mirror::repeat_build(const Item &item, const repeat::Plan &plan, RepeatPublished *out) const {
  std::vector<Command> wide;
  out->counter = item.state.content_version;
  out->plan = plan;
  out->result = repeat::widen(item.state.commands.vector(), plan, max_commands_, &wide);
  out->commands = out->result == repeat::Widened::Widened ? SharedVector<Command>(std::move(wide))
                                                          : item.state.commands;
}

void Mirror::repeat_refresh(Item *item) {
  // Widened again only when the commands, the source's repeat or the basis changed.
  const repeat::Plan plan = repeat_plan(*item);
  RepeatPublished *held = item->repeat_published.get();
  if (held != nullptr && held->counter == item->state.content_version && held->plan == plan) {
    return;
  }
  auto next = std::make_unique<RepeatPublished>();
  repeat_build(*item, plan, next.get());
  // An equal list is published again as the very one before, with no encode and no SHA-256 (HC2).
  if (held != nullptr && command_lists_equal_bits(next->commands.vector(), held->commands.vector())) {
    next->commands = held->commands;
    next->digest = held->digest;
  } else {
    next->digest = command_list_digest(next->commands.vector(), &digest_scratch_);
    ++stats_.cv_digests;
  }
  item->repeat_published = std::move(next);
}

void Mirror::repeat_apply(const RepeatPublished &published, ItemState *state) {
  if (state->custom_rect && published.result != repeat::Widened::Refused &&
      (published.result == repeat::Widened::Widened || state->commands.empty())) {
    state->custom_rect_rect = repeat::cover(state->custom_rect_rect, published.plan);
  }
  state->commands = published.commands;
}

void Mirror::stamp_cv(const Item &item, ItemState *state) const {
  if (!v11_.cv_churn) {
    state->content_version = item.cv_digest;
  }
}

void Mirror::stamp_cv_fresh(const Item &item, ItemState *state) const {
  if (item.repeated) {
    RepeatPublished fresh;
    repeat_build(item, repeat_plan(item), &fresh);
    repeat_apply(fresh, state);
    if (!v11_.cv_churn) {
      state->content_version = command_list_digest(fresh.commands.vector());
    }
    return;
  }
  if (v11_.cv_churn) {
    return;
  }
  if (item.cv_digest_set && item.cv_digest_of == item.state.content_version) {
    stamp_cv(item, state);
    return;
  }
  // refresh_cv's decision, computed without touching the item's cache.
  const SharedVector<Command> &now = item.state.commands;
  const bool same =
      item.cv_digest_set &&
      (now.shares(item.cv_commands) ||
       (v11_.rerecord_stale ? same_command_kinds(now.vector(), item.cv_commands.vector())
                            : command_lists_equal_bits(now.vector(), item.cv_commands.vector())));
  if (same) {
    state->commands = item.cv_commands;
    stamp_cv(item, state);
    return;
  }
  state->content_version = command_list_digest(now.vector());
}

bool Mirror::flipbook_target(std::uint64_t rid, flipbooks::Target *target) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto *item = peek_item(rid);
  if (!item) return false;
  if (item->state.commands.empty()) {
    // During creation the commands can arrive after the host calls the API.
    target->item = item->state.id;
    return true;
  }
  // The index is one into the published list: a repeated item's copies hold several such rects,
  // and pair with nothing.
  auto state = item->state;
  stamp_cv_fresh(*item, &state);
  const auto command = flipbooks::command_index(state);
  if (!command) return true;
  *target = {state.id, *command, state.content_version, state.commands[*command].rect};
  return true;
}

void Mirror::publish_items(const std::set<std::uint32_t> &withheld, ItemsPublished *out) {
  ItemMap::Map &map = items_.unmarked();
  const bool full = !pub_valid_ || items_.all_dirty_;
  // 1. The items to visit: those marked since the last snapshot, those erased, and those entering
  // or leaving a withheld subtree; every item when the whole table moved.
  std::vector<std::uint32_t> visit;
  if (withheld != withheld_prev_) {
    // Merge the two sets once. A returning item may have fallen below the receiver's
    // high-water mark even if its ID has never been sent. Allocate in old ID order,
    // before collecting dirty marks (including parents outside the returning set).
    std::map<std::uint32_t, std::uint32_t> renamed;
    auto now = withheld.begin();
    for (const auto id : withheld_prev_) {
      while (now != withheld.end() && *now < id) {
        if (!full) visit.push_back(*now);
        ++now;
      }
      if (now != withheld.end() && *now == id) {
        ++now;
        continue;
      }
      const Item *item = items_.find(id);
      if (item && !item->published) renamed.emplace(id, next_item_id_++);
    }
    if (!full) visit.insert(visit.end(), now, withheld.end());
    rekey_items(renamed);  // old IDs are gone, new IDs dirty
    withheld_prev_ = withheld;
  }
  if (full) {
    ++stats_.hc_full_rebuilds;
    pub_items_.clear();
    pub_canvases_.clear();
    pub_.clear();
    item_ties_.clear();
    canvas_ties_.clear();
    tie_count_.clear();
    level_.clear();
    item_level_.clear();
    mm_refs_.clear();
    pt_refs_.clear();
    material_users_.clear();
    cyclic_items_.clear();
    repeat_refused_ = {};
    mm_verdicts_.clear();
    pt_verdicts_.clear();
    material_verdicts_.clear();
    visit.reserve(map.size());
    for (auto &entry : map) {
      entry.second.dirty = false;
      visit.push_back(entry.first);
    }
  } else {
    visit.reserve(items_.dirty_.size() + items_.gone_.size());
    for (std::uint32_t id : items_.dirty_) {
      const auto it = map.find(id);
      if (it != map.end()) {
        it->second.dirty = false;
      }
      visit.push_back(id);
    }
    visit.insert(visit.end(), items_.gone_.begin(), items_.gone_.end());
    std::sort(visit.begin(), visit.end());
    visit.erase(std::unique(visit.begin(), visit.end()), visit.end());
  }
  stats_.hc_dirty_marks_dropped = items_.dropped_;
  items_.dirty_.clear();
  items_.gone_.clear();
  items_.all_dirty_ = false;
  pub_valid_ = true;
  stats_.hc_items_visited += visit.size();

  const auto live = [&map, &withheld](std::uint32_t id) -> Item * {
    const auto it = map.find(id);
    return it != map.end() && withheld.count(id) == 0 ? &it->second : nullptr;
  };
  std::vector<std::uint32_t> derive;  // items whose own entries may have changed
  std::vector<std::uint32_t> tie_items;  // containers whose draw-index ties may have changed
  std::vector<std::uint32_t> tie_canvases;
  const auto container = [&tie_items, &tie_canvases](const ParentRef &parent) {
    if (parent.kind == ParentKind::Item) {
      tie_items.push_back(parent.id);
    } else if (parent.kind == ParentKind::Canvas) {
      tie_canvases.push_back(parent.id);
    }
  };
  const auto uncount = [this](PubItem *pub) {
    if (!pub->counted) {
      return;
    }
    for (std::uint32_t id : pub->multimeshes) {
      const auto it = mm_refs_.find(id);
      if (--it->second == 0) {
        mm_refs_.erase(it);
      }
    }
    for (std::uint32_t id : pub->particles) {
      const auto it = pt_refs_.find(id);
      if (--it->second == 0) {
        pt_refs_.erase(it);
      }
    }
    pub->multimeshes.clear();
    pub->particles.clear();
    pub->counted = false;
  };

  ++material_walk_;
  command_pool_.next_publication();
  // 2. Each visited item: its published entry (republished only when it really differs), its
  // references, and the containers and items whose derived parts it can move.
  for (std::uint32_t id : visit) {
    Item *item = live(id);
    const auto found = pub_.find(id);
    PubItem *pub = found != pub_.end() ? &found->second : nullptr;
    const ItemState *old = pub_items_.find(id);
    if (item == nullptr) {
      if (old != nullptr) {
        container(old->parent);
      }
      tie_items.push_back(id);
      derive.push_back(id);
      if (pub != nullptr) {
        uncount(pub);
        pub->own_valid = false;
        if (pub->repeat_refused != 0) {
          --repeat_refused_[pub->repeat_refused - 1];
          pub->repeat_refused = 0;
        }
      }
      if (old != nullptr) {
        pub_items_.erase(id);
        ++stats_.hc_items_republished;
      }
      continue;
    }
    if (pub == nullptr) {
      pub = &pub_[id];
    }
    ItemState &state = item->state;
    // A repeated item publishes its widened list: `state` holds it until the end of this turn,
    // and the recorded one again afterwards.
    const RepeatPublished *wide = nullptr;
    SharedVector<Command> recorded;
    const rs2::Rect4 recorded_rect = state.custom_rect_rect;
    if (item->repeated) {
      repeat_refresh(item);
      wide = item->repeat_published.get();
      recorded = state.commands;
      repeat_apply(*wide, &state);
    } else {
      item->repeat_published.reset();
      refresh_cv(item);
    }
    const std::uint8_t refused =
        wide != nullptr && wide->result == repeat::Widened::Refused ? (wide->plan.mirroring ? 2 : 1)
                                                                    : 0;
    if (pub->repeat_refused != refused) {
      if (pub->repeat_refused != 0) {
        --repeat_refused_[pub->repeat_refused - 1];
      }
      if (refused != 0) {
        ++repeat_refused_[refused - 1];
      }
      pub->repeat_refused = refused;
    }
    // refresh_cv publishes an equal re-record as the very list published before, so a shared list
    // answers for every comparison and walk over the commands below.
    const bool same_commands = old != nullptr && old->commands.shares(state.commands);
    // A tie reads the children of a container, and of each its index and whether it draws.
    const auto draws = [](const ItemState &s) { return !s.commands.empty() || !s.children.empty(); };
    if (old == nullptr || old->parent.kind != state.parent.kind ||
        old->parent.id != state.parent.id || old->draw_index != state.draw_index ||
        draws(*old) != draws(state)) {
      if (old != nullptr) {
        container(old->parent);
      }
      container(state.parent);
    }
    if (old == nullptr || old->children != state.children) {
      tie_items.push_back(id);
    }
    {
      // Compared in place under the published content_version; copied only when it differs.
      const std::uint64_t counter = state.content_version;
      if (wide == nullptr) {
        stamp_cv(*item, &state);
      } else if (!v11_.cv_churn) {
        state.content_version = wide->digest;
      }
      if (old == nullptr || item_state_difference(*old, state) != nullptr) {
        pub_items_.set(state);
        ++stats_.hc_items_republished;
      }
      state.content_version = counter;
    }
    item->published = true;
    if (!same_commands || !pub->counted) {
      uncount(pub);
      for (const Command &command : state.commands) {
        if (command.kind == CommandKind::AddMultimesh) {
          pub->multimeshes.push_back(command.multimesh);
          ++mm_refs_[command.multimesh];
        } else if (command.kind == CommandKind::AddParticles) {
          pub->particles.push_back(command.particles);
          ++pt_refs_[command.particles];
        }
      }
      pub->counted = true;
    }
    const std::uint8_t own_flags =
        static_cast<std::uint8_t>((item->unknown_material ? 1 : 0) |
                                  (item->instance_param_unsupported.empty() ? 0 : 2) |
                                  (item->unsupported_skeleton ? 4 : 0));
    if (!same_commands || pub->own_flags != own_flags) {
      pub->own_flags = own_flags;
      pub->own_valid = false;
    }
    // D9: what decides the effective material of this item and of every descendant that uses its
    // parent's material. When it moved, those descendants' entries are rederived too.
    const ItemState &now = item->state;
    const std::array<std::uint32_t, 5> key = {
        now.has_material ? now.material + 1u : 0u, now.use_parent_material ? 1u : 0u,
        static_cast<std::uint32_t>(now.parent.kind), now.parent.id,
        item->unknown_material ? 1u : 0u};
    if (!pub->has_material_key || pub->material_key != key) {
      pub->has_material_key = true;
      pub->material_key = key;
      pub->own_valid = false;
      std::vector<std::uint32_t> stack(now.children.begin(), now.children.end());
      while (!stack.empty()) {
        const std::uint32_t child = stack.back();
        stack.pop_back();
        const Item *c = items_.find(child);
        if (c == nullptr || !c->state.use_parent_material) {
          continue;
        }
        // Once per publication: parents can form a cycle, and nothing moves under the lock.
        PubItem &reached = pub_[child];
        if (reached.material_walk == material_walk_) {
          continue;
        }
        reached.material_walk = material_walk_;
        derive.push_back(child);
        stack.insert(stack.end(), c->state.children.begin(), c->state.children.end());
      }
    }
    if (!pub->own_valid) {
      derive.push_back(id);
    }
    if (wide != nullptr) {
      state.commands = std::move(recorded);
      state.custom_rect_rect = recorded_rect;
    }
  }

  // The effective material of an item in a parent cycle also depends on the number of items.
  if (material_item_count_ != items_.size()) {
    material_item_count_ = items_.size();
    derive.insert(derive.end(), cyclic_items_.begin(), cyclic_items_.end());
  }

  // 3. The inputs other items' entries read. A texture or mesh turning unsupported (or back), or
  // a referenced multimesh's, emitter's or effective material's verdict moving, rederives every
  // item: rare, and cheaper than keeping reverse dependencies.
  // HC4b: the snapshot compared the marked textures' and meshes' inputs before this call
  // (hc_inputs_moved_), instead of a walk over both tables.
  bool all = full || hc_inputs_moved_;
  std::vector<std::uint32_t> derived;
  const auto derive_list = [&]() {
    derived = derive;
    if (all) {
      derived.reserve(derived.size() + map.size());
      for (const auto &entry : map) {
        derived.push_back(entry.first);
      }
    }
    std::sort(derived.begin(), derived.end());
    derived.erase(std::unique(derived.begin(), derived.end()), derived.end());
  };
  // Each rederived item's effective material, counted per material.
  const auto count_materials = [&]() {
    for (std::uint32_t id : derived) {
      const Item *item = live(id);
      bool cyclic = false;
      const std::uint32_t effective = item != nullptr ? effective_material(*item, &cyclic) : 0;
      auto found = pub_.find(id);
      if (found == pub_.end()) {
        if (effective == 0 && !cyclic) {
          continue;
        }
        found = pub_.emplace(id, PubItem()).first;
      }
      PubItem &pub = found->second;
      if (pub.cyclic != cyclic) {
        pub.cyclic = cyclic;
        if (cyclic) {
          cyclic_items_.insert(id);
        } else {
          cyclic_items_.erase(id);
        }
      }
      if (pub.material == effective) {
        continue;
      }
      if (pub.material != 0) {
        const auto it = material_users_.find(pub.material);
        if (--it->second == 0) {
          material_users_.erase(it);
        }
      }
      if (effective != 0) {
        ++material_users_[effective];
      }
      pub.material = effective;
      pub.own_valid = false;
    }
  };
  derive_list();
  count_materials();
  {
    // Each referenced id's verdict, updated in place (no per-snapshot map); an id no longer
    // referenced leaves its map.
    bool moved = false;
    const auto update = [&moved](std::map<std::uint32_t, bool> *verdicts,
                                 const std::map<std::uint32_t, std::uint32_t> &refs,
                                 const auto &verdict_of) {
      for (const auto &entry : refs) {
        const bool bad = verdict_of(entry.first);
        const auto placed = verdicts->emplace(entry.first, bad);
        if (!placed.second && placed.first->second != bad) {
          moved = true;
          placed.first->second = bad;
        }
      }
      if (verdicts->size() != refs.size()) {
        for (auto it = verdicts->begin(); it != verdicts->end();) {
          it = refs.count(it->first) == 0 ? verdicts->erase(it) : std::next(it);
        }
      }
    };
    update(&mm_verdicts_, mm_refs_, [this](std::uint32_t id) {
      const auto mm = multimeshes_.find(id);
      return mm != multimeshes_.end() &&
             wire_multimesh(mm->second).status == MultimeshStatus::Unsupported;
    });
    update(&pt_verdicts_, pt_refs_, [this](std::uint32_t id) {
      const auto pt = particles_.find(id);
      return pt != particles_.end() &&
             wire_particles(pt->second, false).status == ParticlesStatus::Unsupported;
    });
    // HC4b: a material's verdict reads only the material, its shader and textures (and the
    // pending set, which moves only with a visited texture), so it is recomputed only in a
    // snapshot that visited one of them.
    if (full || hc_verdict_inputs_moved_) {
      update(&material_verdicts_, material_users_,
             [this](std::uint32_t id) { return material_unsupported(id); });
    } else if (!materials_.dirty_.empty() || !materials_.gone_.empty()) {
      // Only materials moved: only their own verdicts can.
      const auto one = [&](std::uint32_t id) {
        const auto verdict = material_verdicts_.find(id);
        if (material_users_.count(id) == 0) {
          if (verdict != material_verdicts_.end()) {
            material_verdicts_.erase(verdict);
          }
          return;
        }
        const bool bad = material_unsupported(id);
        if (verdict == material_verdicts_.end()) {
          material_verdicts_.emplace(id, bad);
        } else if (verdict->second != bad) {
          moved = true;
          verdict->second = bad;
        }
      };
      for (std::uint32_t id : materials_.dirty_) {
        one(id);
      }
      for (std::uint32_t id : materials_.gone_) {
        one(id);
      }
    }
    if (moved && !all) {
      all = true;
      derive_list();
      count_materials();
    }
  }
  // own_entries' material verdicts: those of every effective material in use (an item rederived
  // below names one of them; a miss is computed and kept until the next update prunes it).
  std::map<std::uint32_t, bool> &memo = material_verdicts_;
  if (all) {
    ++stats_.hc_derived_all;
  }

  // 4. The own item-level entries of every rederived item.
  std::vector<std::uint32_t> buckets;  // items whose list of entries may have changed
  std::vector<UnsupportedRef> own;
  for (std::uint32_t id : derived) {
    auto found = pub_.find(id);
    if (!all && found != pub_.end() && found->second.own_valid) {
      continue;
    }
    own.clear();
    if (const Item *item = live(id)) {
      own_entries(*item, &memo, &own);
    }
    if (found == pub_.end()) {
      if (own.empty()) {
        continue;
      }
      found = pub_.emplace(id, PubItem()).first;
    }
    if (refs_equal(found->second.own, own)) {
      found->second.own_valid = true;
      continue;
    }
    if (hc_stale_derived_ && !hc_stale_derived_used_) {
      hc_stale_derived_used_ = true;  // hc-stale-derived: this item keeps its stale entries
      continue;
    }
    found->second.own.swap(own);
    found->second.own_valid = true;
    buckets.push_back(id);
  }

  // 5. Canvases (a handful: compared whole), then the draw-index ties of every container a
  // visited item or a changed canvas can move.
  for (const auto &entry : canvases_) {
    const CanvasState *old = pub_canvases_.find(entry.first);
    if (old == nullptr || canvas_state_difference(*old, entry.second.state) != nullptr) {
      pub_canvases_.set(entry.second.state);
      tie_canvases.push_back(entry.first);
    }
  }
  {
    std::vector<std::uint32_t> removed;
    for (const CanvasState &canvas : pub_canvases_) {
      if (canvases_.count(canvas.id) == 0) {
        removed.push_back(canvas.id);
      }
    }
    for (std::uint32_t id : removed) {
      pub_canvases_.erase(id);
      tie_canvases.push_back(id);
    }
  }
  for (std::vector<std::uint32_t> *list : {&tie_items, &tie_canvases}) {
    std::sort(list->begin(), list->end());
    list->erase(std::unique(list->begin(), list->end()), list->end());
  }
  const auto retie = [this, &buckets](std::vector<std::uint32_t> *cached,
                                      const std::vector<UnsupportedRef> &ties) {
    std::vector<std::uint32_t> reps;
    reps.reserve(ties.size());
    for (const UnsupportedRef &ref : ties) {
      reps.push_back(ref.item);
    }
    if (*cached == reps) {
      return;
    }
    for (std::uint32_t rep : *cached) {
      const auto it = tie_count_.find(rep);
      if (--it->second == 0) {
        tie_count_.erase(it);
      }
      buckets.push_back(rep);
    }
    for (std::uint32_t rep : reps) {
      ++tie_count_[rep];
      buckets.push_back(rep);
    }
    cached->swap(reps);
  };
  std::vector<UnsupportedRef> ties;
  for (std::uint32_t id : tie_items) {
    ties.clear();
    if (const Item *item = live(id)) {
      find_ties(item->state.children, &ties);
    }
    const auto found = item_ties_.find(id);
    if (found == item_ties_.end() && ties.empty()) {
      continue;
    }
    std::vector<std::uint32_t> &cached = found != item_ties_.end() ? found->second : item_ties_[id];
    retie(&cached, ties);
    if (cached.empty()) {
      item_ties_.erase(id);
    }
  }
  for (std::uint32_t id : tie_canvases) {
    ties.clear();
    const auto canvas = canvases_.find(id);
    if (canvas != canvases_.end()) {
      find_ties(canvas->second.state.items, &ties);
    }
    const auto found = canvas_ties_.find(id);
    if (found == canvas_ties_.end() && ties.empty()) {
      continue;
    }
    std::vector<std::uint32_t> &cached =
        found != canvas_ties_.end() ? found->second : canvas_ties_[id];
    retie(&cached, ties);
    if (cached.empty()) {
      canvas_ties_.erase(id);
    }
  }

  // 6. Each item's entries (its own and the ties naming it, in item-level order), and the
  // concatenation, rebuilt only when one of them changed.
  std::sort(buckets.begin(), buckets.end());
  buckets.erase(std::unique(buckets.begin(), buckets.end()), buckets.end());
  bool level_changed = full;
  for (std::uint32_t id : buckets) {
    std::vector<UnsupportedRef> bucket;
    const auto pub = pub_.find(id);
    if (pub != pub_.end()) {
      bucket = pub->second.own;
    }
    const auto count = tie_count_.find(id);
    for (std::uint32_t k = 0; count != tie_count_.end() && k < count->second; ++k) {
      bucket.push_back(tie_entry(id));
    }
    std::sort(bucket.begin(), bucket.end(), item_level_before);
    const auto held = level_.find(id);
    if (bucket.empty()) {
      if (held != level_.end()) {
        level_.erase(held);
        level_changed = true;
      }
    } else if (held == level_.end() || !refs_equal(held->second, bucket)) {
      level_[id] = std::move(bucket);
      level_changed = true;
    }
  }
  if (level_changed) {
    item_level_.clear();
    for (const auto &entry : level_) {
      item_level_.insert(item_level_.end(), entry.second.begin(), entry.second.end());
    }
  }
  // An erased item leaves nothing behind.
  for (std::uint32_t id : visit) {
    if (map.count(id) == 0) {
      const auto pub = pub_.find(id);
      if (pub != pub_.end() && pub->second.own.empty() && !pub->second.counted &&
          pub->second.material == 0) {
        pub_.erase(pub);
      }
    }
  }

  for (const auto &entry : mm_refs_) {
    out->multimeshes.insert(out->multimeshes.end(), entry.first);
  }
  for (const auto &entry : pt_refs_) {
    out->particles.insert(out->particles.end(), entry.first);
  }
}

void Mirror::full_walk_items(const std::set<std::uint32_t> &withheld, FullWalk *out) const {
  // The items walk as every snapshot ran it before HC4a (P3-CAP's single walk): the published
  // items with their content_version, the item-level entries and draw-index ties sorted, the
  // multimeshes and emitters the published items name and the lowering flags.
  std::map<std::uint32_t, bool> memo;
  out->items.reserve(items_.size());
  for (const auto &entry : items_.all()) {
    if (withheld.count(entry.first) != 0) {
      continue;
    }
    const Item &item = entry.second;
    ItemState state = item.state;
    stamp_cv_fresh(item, &state);
    own_entries(item, &memo, &out->item_level);
    find_ties(item.state.children, &out->item_level);
    for (const Command &command : state.commands) {
      if (command.kind == CommandKind::AddMultimesh) {
        out->refs.multimeshes.insert(command.multimesh);
      } else if (command.kind == CommandKind::AddParticles) {
        out->refs.particles.insert(command.particles);
      }
    }
    out->items.push_back(std::move(state));
  }
  for (const auto &entry : canvases_) {
    find_ties(entry.second.state.items, &out->item_level);
    out->canvases.push_back(entry.second.state);
  }
  std::sort(out->item_level.begin(), out->item_level.end(), item_level_before);
}

void Mirror::full_walk_resources(FullWalk *out) const {
  // The resource half of every snapshot as it was built before HC4b: every texture, mesh, shader
  // and material entry rebuilt, the payload map filled in table order (the first entry naming a
  // hash supplies its bytes), and the name index counted over the entries.
  const auto count_name = [out](const std::string &hash, std::uint64_t bytes, NameKind kind) {
    NameCount &count = out->names[hash];
    if (count.main == 0 && count.variant == 0) {
      count.payload_bytes = bytes;
    }
    ++(kind == NameKind::Variant ? count.variant : count.main);
    if (kind == NameKind::AstcProof) ++count.astc_proof;
  };
  for (const auto &entry : textures_.all()) {
    const Texture &texture = entry.second;
    if (pending_ids_.count(entry.first) != 0) {
      Texture shown = texture;
      shown.status = TextureStatus::Unsupported;
      shown.has_reason = true;
      shown.reason = TextureReason::DeliveryPending;
      out->textures.push_back(wire_entry(shown, canvas2d_));
    } else {
      out->textures.push_back(wire_entry(texture, canvas2d_));
      if (texture.kind == TextureKind::Image && texture.status == TextureStatus::Ok &&
          texture.bytes != nullptr) {
        out->payloads.emplace(texture.copy.hash, texture.bytes);
        variant_bodies_of(out->textures.back(), texture.copy, texture.generated,
                          [&](const auto &hash, const auto &body) {
                            out->payloads.emplace(hash, body);
                          });
      } else if (texture.job != nullptr && texture.kind == TextureKind::Image &&
                 texture.status == TextureStatus::Ok) {
        out->jobs.push_back(entry.first);
      }
    }
    texture_entry_names(out->textures.back(), count_name);
  }
  for (const auto &entry : meshes_.all()) {
    std::vector<std::pair<std::string, PayloadPtr>> pairs;
    out->meshes.push_back(wire_mesh_peek(entry.second, &pairs));
    for (auto &pair : pairs) {
      out->payloads.emplace(pair.first, std::move(pair.second));
    }
    for (const MeshSurface &surface : out->meshes.back().surfaces) {
      if (surface.hash_is_key) {
        out->keyed_surfaces = true;
        out->keyed_bytes += surface.payload_bytes;
      }
    }
    mesh_entry_names(out->meshes.back(), count_name);
  }
  for (const auto &entry : shaders_.all()) {
    const Shader &shader = entry.second;
    ShaderEntry wire = wire_shader(shader);
    if (carry_shader_time_ && wire.status == ShaderStatus::Ok &&
        std::find(wire.uses.begin(), wire.uses.end(), ShaderUse::Time) != wire.uses.end()) {
      out->time_read = true;
    }
    if (wire.status == ShaderStatus::Ok && wire.has_source &&
        wire.source == ShaderSource::Payload && wire.has_hash && shader.bytes != nullptr) {
      out->payloads.emplace(wire.hash, shader.bytes);
    }
    shader_entry_names(wire, count_name);
    out->shaders.push_back(std::move(wire));
  }
  for (const auto &entry : materials_.all()) {
    out->materials.push_back(wire_material(entry.second));
  }
}

void Mirror::shadow_compare(const FullWalk &walk, const ItemsPublished &refs, Captured *captured) {
  Snapshot *out = &captured->state;
  ++stats_.hc_shadow_checked;
  std::string diff;
  if (walk.withheld_differs) {
    diff = "withheld: the items left out differ from the full walk's";
  }
  if (diff.empty() && walk.items.size() != out->items.size()) {
    diff = "items: " + u64(out->items.size()) + " entries, the full walk " + u64(walk.items.size());
  }
  std::size_t i = 0;
  for (auto it = out->items.begin(); diff.empty() && it != out->items.end(); ++it, ++i) {
    if (it->id != walk.items[i].id) {
      diff = "items id " + u64(it->id) + ": the full walk has id " + u64(walk.items[i].id) + " there";
    } else if (const char *field = item_state_difference(walk.items[i], *it)) {
      diff = "items id " + u64(it->id) + ": " + field;
    }
  }
  if (diff.empty() && walk.canvases.size() != out->canvases.size()) {
    diff = "canvases: " + u64(out->canvases.size()) + " entries, the full walk " +
           u64(walk.canvases.size());
  }
  i = 0;
  for (auto it = out->canvases.begin(); diff.empty() && it != out->canvases.end(); ++it, ++i) {
    if (const char *field = canvas_state_difference(walk.canvases[i], *it)) {
      diff = "canvases id " + u64(it->id) + ": " + field;
    }
  }
  if (diff.empty() && !refs_equal(walk.item_level, item_level_)) {
    std::size_t k = 0;
    while (k < walk.item_level.size() && k < item_level_.size() &&
           refs_equal({walk.item_level[k]}, {item_level_[k]})) {
      ++k;
    }
    const UnsupportedRef &at = k < walk.item_level.size() ? walk.item_level[k] : item_level_[k];
    diff = "unsupported id " + u64(at.item) + ": " + at.op + " (" + u64(item_level_.size()) +
           " item-level entries, the full walk " + u64(walk.item_level.size()) + ")";
  }
  if (diff.empty() && walk.refs.multimeshes != refs.multimeshes) {
    diff = "multimeshes: the items' references differ";
  }
  if (diff.empty() && walk.refs.particles != refs.particles) {
    diff = "particles: the items' references differ";
  }
  // HC4b: the resource tables entry by entry, the payload map, the name index and the flags they
  // derive.
  const auto compare_table = [&diff](const char *name, const auto &table, const auto &walked,
                                     const auto &difference) {
    if (!diff.empty()) {
      return;
    }
    if (walked.size() != table.size()) {
      diff = std::string(name) + ": " + u64(table.size()) + " entries, the full walk " +
             u64(walked.size());
      return;
    }
    std::size_t k = 0;
    for (auto it = table.begin(); it != table.end(); ++it, ++k) {
      if (const char *field = difference(walked[k], *it)) {
        diff = std::string(name) + " id " + u64(it->id) + ": " + field;
        return;
      }
    }
  };
  compare_table("textures", out->textures, walk.textures, texture_entry_difference);
  compare_table("meshes", out->meshes, walk.meshes, mesh_entry_difference);
  compare_table("shaders", out->shaders, walk.shaders, shader_entry_difference);
  compare_table("materials", out->materials, walk.materials, material_entry_difference);
  if (diff.empty()) {
    if (captured->payloads.size() != walk.payloads.size()) {
      diff = "payloads: " + u64(captured->payloads.size()) + " hashes, the full walk " +
             u64(walk.payloads.size());
    } else {
      auto w = walk.payloads.begin();
      for (auto it = captured->payloads.begin(); it != captured->payloads.end(); ++it, ++w) {
        const bool same_bytes =
            it->second == w->second ||
            (it->second != nullptr && w->second != nullptr && *it->second == *w->second);
        if (it->first != w->first || !same_bytes) {
          diff = "payloads hash " + it->first.substr(0, 16) + ": differs from the full walk's " +
                 w->first.substr(0, 16);
          break;
        }
      }
    }
  }
  if (diff.empty() && serving_index_) {
    std::set<std::string> excluded;
    for (const MeshEntry &entry : walk.meshes) {
      if (!entry.dynamic || entry.status != MeshStatus::Ok) {
        continue;
      }
      for (const MeshSurface &surface : entry.surfaces) {
        if (walk.payloads.count(surface.hash) != 0 && walk.names.count(surface.hash) == 0) {
          excluded.insert(surface.hash);
        }
      }
    }
    const auto serving = captured->serving_payloads();
    if (captured->dynamic_only.size() != excluded.size() ||
        serving.size() != walk.payloads.size() - excluded.size()) {
      diff = "serving: payload membership count differs from the full walk";
    }
    for (const auto &entry : walk.payloads) {
      const bool exclude = excluded.count(entry.first) != 0;
      if ((captured->dynamic_only.count(entry.first) != 0) != exclude ||
          (serving.count(entry.first) == 0) != exclude) {
        diff = "serving: payload membership differs from the full walk";
        break;
      }
    }
  }
  if (diff.empty() && captured->payloads.weight() != [&walk]() {
        std::uint64_t total = 0;
        for (const auto &entry : walk.payloads) {
          total += entry.second != nullptr ? entry.second->held_bytes() : 0;
        }
        return total;
      }()) {
    diff = "payloads: the map's byte total differs from the full walk's";
  }
  if (diff.empty()) {
    std::uint64_t inline_main = 0;
    std::uint64_t inline_without_astc = 0;
    std::uint64_t inline_any = 0;
    for (const auto &entry : walk.names) {
      const NameCount &c = entry.second;
      inline_main += c.main != 0 && c.payload_bytes <= inline_max_ ? 1 : 0;
      inline_without_astc += c.main > c.astc_proof && c.payload_bytes <= inline_max_ ? 1 : 0;
      inline_any += c.payload_bytes <= inline_max_ ? 1 : 0;
      const NameIndex::value_type *found = captured->names.find_entry(entry.first);
      if (found == nullptr || found->second.main != c.main ||
          found->second.astc_proof != c.astc_proof ||
          found->second.variant != c.variant || found->second.payload_bytes != c.payload_bytes) {
        diff = "names hash " + entry.first.substr(0, 16) + ": the index counts differ";
        break;
      }
    }
    if (diff.empty() && captured->names.size() != walk.names.size()) {
      diff = "names: " + u64(captured->names.size()) + " hashes, the full walk " +
             u64(walk.names.size());
    }
    if (diff.empty() && (captured->inline_count != inline_main ||
                         captured->inline_count_without_astc != inline_without_astc ||
                         captured->inline_count_variants != inline_any)) {
      diff = "names: the inline counts differ (" + u64(captured->inline_count) + ", the full walk " +
             u64(inline_main) + ")";
    }
  }
  if (diff.empty()) {
    std::vector<std::uint32_t> jobs;
    for (const PendingTexture &p : captured->pending) {
      jobs.push_back(p.index < out->textures.size() ? out->textures[p.index].id : 0);
    }
    if (jobs != walk.jobs) {
      diff = "pending: the textures a worker holds differ";
    } else if (captured->keyed_surfaces != walk.keyed_surfaces) {
      diff = "flags: keyed_surfaces differs";
    } else if (captured->keyed_bytes != walk.keyed_bytes) {
      diff = "keyed: the keyed surfaces' bytes (" + u64(captured->keyed_bytes) +
             ") differ from the full walk's (" + u64(walk.keyed_bytes) + ")";
    } else if (out->shader_time.has_value() != walk.time_read) {
      diff = "flags: shader_time differs";
    }
  }
  // The full walk's snapshot: this one with its items, canvases and item-level entries replaced
  // (fresh entries, so make_patch compares every one of them field by field).
  Snapshot full = *out;
  full.items = SharedTable<ItemState>(walk.items);
  full.canvases = SharedTable<CanvasState>(walk.canvases);
  full.textures = SharedTable<TextureEntry>(walk.textures);
  full.meshes = SharedTable<MeshEntry>(walk.meshes);
  full.shaders = SharedTable<ShaderEntry>(walk.shaders);
  full.materials = SharedTable<MaterialEntry>(walk.materials);
  full.unsupported.resize(out->unsupported.size() - item_level_.size());
  full.unsupported.insert(full.unsupported.end(), walk.item_level.begin(), walk.item_level.end());
  if (diff.empty()) {
    TxMeta meta;
    meta.seq = out->seq;
    meta.frame = out->frame;
    std::vector<std::uint8_t> a;
    std::vector<std::uint8_t> b;
    if (hc_shadow_have_prev_) {
      meta.base_seq = hc_shadow_prev_.seq;
      a = encode_transaction(make_patch(hc_shadow_prev_, *out, meta));
      b = encode_transaction(make_patch(hc_shadow_prev_full_, full, meta));
    } else {
      a = encode_transaction(make_full(*out, meta));
      b = encode_transaction(make_full(full, meta));
    }
    if (a != b) {
      diff = "patch: the encoded transactions differ (" + u64(a.size()) + " bytes, the full walk's " +
             u64(b.size()) + ")";
    }
  }
  if (diff.empty()) {
    // HC4b: the /11 record plan over the differing entries equals records_before's full walk,
    // with and without texture variants.
    for (const bool variants : {false, true}) {
      InlinePolicy policy;
      policy.inline_max_bytes = inline_max_;
      policy.inline_variants = variants;
      const Captured *base = hc_shadow_have_prev_ ? &hc_shadow_prev_captured_ : nullptr;
      const RecordPlan plan = plan_v11_records(base, *captured, policy);
      const std::vector<PayloadName> want =
          records_before(base != nullptr ? &base->state : nullptr, *out, policy);
      bool same = plan.records.size() == want.size() &&
                  plan.inline_count == inline_names(*out, policy).size();
      for (std::size_t k = 0; same && k < want.size(); ++k) {
        same = plan.records[k].hash == want[k].hash &&
               plan.records[k].payload_bytes == want[k].payload_bytes;
      }
      if (!same) {
        diff = std::string("records: the plan over the differing entries differs from the full "
                           "walk's (") +
               u64(plan.records.size()) + " records, the full walk " + u64(want.size()) +
               (variants ? ", with variants)" : ")");
        break;
      }
    }
  }
  if (diff.empty()) {
    diff = reference_difference();
  }
  hc_shadow_prev_ = *out;
  hc_shadow_prev_full_ = std::move(full);
  hc_shadow_prev_captured_ = *captured;
  hc_shadow_have_prev_ = true;
  if (!diff.empty()) {
    ++stats_.hc_shadow_mismatches;
    g_hc_shadow_mismatches.fetch_add(1);
    if (hc_shadow_failure_.empty()) {
      hc_shadow_failure_ = diff + " at frame " + u64(out->frame);
      log_line("hc-shadow-mismatch: " + hc_shadow_failure_);
    }
  }
}

}  // namespace rs
}  // namespace grc
