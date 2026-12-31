#include "rs_once_hold.h"

#include "rs2_diff.h"
#include "rs_texture_status.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <tuple>
#include <utility>

namespace grc::rs {
namespace {

using namespace rs2;
using Id = OnceHold::Id;
using Allocate = OnceHold::Allocate;
using IdMap = std::map<Id, Id>;
using IdMaps = std::array<IdMap, static_cast<std::size_t>(OnceTable::Count)>;

IdMap &ids_for(IdMaps &maps, OnceTable table) { return maps[static_cast<std::size_t>(table)]; }
const IdMap &ids_for(const IdMaps &maps, OnceTable table) { return maps[static_cast<std::size_t>(table)]; }

Id renamed(const IdMaps &maps, OnceTable table, Id id) {
  const auto &map = ids_for(maps, table);
  const auto it = map.find(id);
  return it == map.end() ? id : it->second;
}

template <class T>
const T *find_row(const std::vector<T> &table, Id id) {
  const auto it = std::lower_bound(table.begin(), table.end(), id,
                                   [](const T &row, Id key) { return row.id < key; });
  return it != table.end() && it->id == id ? &*it : nullptr;
}

template <class T>
void add_row(std::vector<T> &table, T row) {
  const auto it = std::lower_bound(table.begin(), table.end(), row.id,
                                   [](const T &entry, Id key) { return entry.id < key; });
  if (it == table.end() || it->id != row.id) table.insert(it, std::move(row));
  else *it = std::move(row);
}

template <class T>
const T *find_row(const SharedTable<T> &table, Id id) { return table.find(id); }

template <class T>
void add_row(SharedTable<T> &table, T row) { table.set(std::move(row)); }

// Match RendererViewport::_sort_active_viewports and the receiver's godot_order.
std::vector<Id> drawing_order(const std::vector<ViewportEntry> &viewports) {
  std::vector<const ViewportEntry *> active;
  for (const auto &v : viewports) if (v.active) active.push_back(&v);
  std::sort(active.begin(), active.end(), [](auto a, auto b) {
    return std::tie(a->active_seq, a->id) > std::tie(b->active_seq, b->id);
  });
  std::vector<Id> result;
  for (const auto *v : active) if (!v->has_parent) result.push_back(v->id);
  result.push_back(0);
  for (std::size_t i = 0; i < result.size(); ++i) {
    for (const auto *v : active) {
      if (v->has_parent && v->parent == result[i]) result.push_back(v->id);
    }
  }
  std::reverse(result.begin(), result.end());
  std::erase(result, 0u);
  return result;
}

bool item_level_before(const UnsupportedRef &a, const UnsupportedRef &b) {
  return std::tuple(a.item, std::string_view(a.op), std::string_view(to_wire(a.reason))) <
         std::tuple(b.item, std::string_view(b.op), std::string_view(to_wire(b.reason)));
}

void sort_diagnostics(Snapshot &state) {
  auto first = std::find_if(state.unsupported.begin(), state.unsupported.end(),
                            [](const auto &ref) { return ref.has_item; });
  std::sort(first, state.unsupported.end(), item_level_before);
  state.unsupported.erase(std::unique(first, state.unsupported.end(), [](const auto &a, const auto &b) {
    return !item_level_before(a, b) && !item_level_before(b, a);
  }), state.unsupported.end());
}

template <class T>
const T *reach_row(const SharedTable<T> &source, SharedTable<T> &target, Id id) {
  const auto *row = source.find_ptr(id);
  if (!row) return nullptr;
  target.set(*row);
  return row->get();
}

template <class T>
const T *reach_row(const std::vector<T> &source, std::vector<T> &target, Id id) {
  const auto *row = find_row(source, id);
  if (row) add_row(target, *row);
  return row;
}

// Per-viewport culling must walk even an item reached from another viewport: the two
// passes can have different masks. Resource and viewport recursion, on the other hand,
// uses the union of everything reached so far.
class Reach {
 public:
  explicit Reach(const Snapshot &source, const Captured *private_inputs = nullptr)
      : source_(source), private_inputs_(private_inputs) {}

  Snapshot from(Id holder) {
    viewport(holder);
    for (const auto &ref : source_.unsupported) {
      if (ref.has_item && result_.items.find(ref.item) &&
          ref.reason != UnsupportedReason::UnsupportedParticles) {
        result_.unsupported.push_back(ref);
      }
    }
    return std::move(result_);
  }

 private:
  void params(const auto &values) {
    for (const Param &value : values) {
      if (value.has_tex) texture(value.tex);
    }
  }

  void texture(Id id) {
    if (id == 0 || !textures_.insert(id).second) return;
    const auto *t = reach_row(source_.textures, result_.textures, id);
    if (!t) return;
    if (t->has_canvas) {
      if (t->canvas.has_diffuse) texture(t->canvas.diffuse);
      if (t->canvas.has_maps) {
        texture(t->canvas.normal);
        texture(t->canvas.specular);
      }
    }
    if (private_inputs_) {
      for (const auto &map : private_inputs_->once_pending_maps) {
        if (map.texture == id) {
          texture(map.normal);
          texture(map.specular);
        }
      }
    }
    if (t->has_target) texture(t->target);
    if (t->kind == TextureKind::Viewport && t->status == TextureStatus::Ok) viewport(t->viewport);
  }

  void shader(Id id) {
    if (result_.shaders.find(id)) return;
    const auto *s = reach_row(source_.shaders, result_.shaders, id);
    if (!s) return;
    for (const auto &ref : s->default_textures) texture(ref.tex);
  }

  void material(Id id) {
    if (result_.materials.find(id)) return;
    const auto *m = reach_row(source_.materials, result_.materials, id);
    if (!m) return;
    if (m->has_shader) shader(m->shader);
    params(m->params);
  }

  void item(Id id, std::uint32_t mask, std::set<Id> &visited) {
    if (!visited.insert(id).second) return;
    const auto *i = source_.items.find(id);
    if (!i || !i->visible || !(i->visibility_layer & mask)) return;
    reach_row(source_.items, result_.items, id);
    if (i->has_material) material(i->material);
    params(i->instance_params);
    if (i->skeleton) reach_row(source_.skeletons, result_.skeletons, i->skeleton);
    for (const Command &cmd : i->commands) {
      if (cmd.has_tex) texture(cmd.tex);
      if (cmd.kind == CommandKind::AddMesh) reach_row(source_.meshes, result_.meshes, cmd.mesh);
      if (cmd.kind == CommandKind::AddMultimesh) {
        const auto *mm = reach_row(source_.multimeshes, result_.multimeshes, cmd.multimesh);
        if (mm && mm->has_mesh) reach_row(source_.meshes, result_.meshes, mm->mesh);
      }
    }
    for (Id child : i->children) item(child, mask, visited);
  }

  void viewport(Id id) {
    if (!viewports_.insert(id).second) return;
    const auto *v = reach_row(source_.viewports, result_.viewports, id);
    if (!v) return;
    std::set<Id> visited;
    for (const auto &row : v->canvases) {
      const auto *c = reach_row(source_.canvases, result_.canvases, row.canvas);
      if (!c) continue;
      for (Id i : c->items) item(i, v->canvas_cull_mask, visited);
      if (private_inputs_) {
        for (const auto &light : private_inputs_->once_pending_lights) {
          if (light.canvas == c->id) texture(light.texture);
        }
      }
      for (const auto &light : source_.lights) {
        if (light.canvas == c->id) {
          add_row(result_.lights, light);
          texture(light.texture);
        }
      }
    }
  }

  const Snapshot &source_;
  const Captured *private_inputs_;
  Snapshot result_;
  std::set<Id> textures_;
  std::set<Id> viewports_;
};

bool target_changed(const ViewportEntry &a, const ViewportEntry &b) {
  return a.size_w != b.size_w || a.size_h != b.size_h || a.transparent != b.transparent ||
         a.msaa_2d != b.msaa_2d || a.hdr_2d != b.hdr_2d;
}

void drawing_fields(ViewportEntry &dst, const ViewportEntry &drawn) {
  dst.canvases = drawn.canvases;
  dst.global_xform = drawn.global_xform;
  dst.canvas_cull_mask = drawn.canvas_cull_mask;
  dst.disable_2d = drawn.disable_2d;
  dst.default_texture_filter = drawn.default_texture_filter;
  dst.default_texture_repeat = drawn.default_texture_repeat;
  dst.snap_2d_transforms = drawn.snap_2d_transforms;
  dst.snap_2d_vertices = drawn.snap_2d_vertices;
}

bool same(const CanvasState &a, const CanvasState &b) { return &a == &b || !canvas_state_difference(a, b); }
bool same(const ItemState &a, const ItemState &b) { return &a == &b || !item_state_difference(a, b); }
bool same(const TextureEntry &a, const TextureEntry &b) { return &a == &b || !texture_entry_difference(a, b); }
bool same(const MeshEntry &a, const MeshEntry &b) { return &a == &b || !mesh_entry_difference(a, b); }
bool same(const ShaderEntry &a, const ShaderEntry &b) { return &a == &b || !shader_entry_difference(a, b); }
bool same(const MaterialEntry &a, const MaterialEntry &b) { return &a == &b || !material_entry_difference(a, b); }
bool same(const ViewportEntry &a, const ViewportEntry &b) { return viewport_entries_equal(a, b); }
bool same(const SkeletonEntry &a, const SkeletonEntry &b) { return skeleton_entries_equal(a, b); }
bool same(const PointLightEntry &a, const PointLightEntry &b) { return light_entries_equal(a, b); }
bool same(const MultimeshEntry &a, const MultimeshEntry &b) { return multimesh_entries_equal(a, b); }

template <class Table>
bool same_table(const Table &a, const Table &b) {
  if (a.size() != b.size()) return false;
  return std::equal(a.begin(), a.end(), b.begin(), [](const auto &x, const auto &y) {
    return x.id == y.id && same(x, y);
  });
}

bool same_reach(Id holder, const Snapshot &a, const Snapshot &b) {
  if (!same_table(a.canvases, b.canvases) || !same_table(a.items, b.items) ||
      !same_table(a.textures, b.textures) || !same_table(a.meshes, b.meshes) ||
      !same_table(a.skeletons, b.skeletons) || !same_table(a.multimeshes, b.multimeshes) ||
      !same_table(a.materials, b.materials) || !same_table(a.shaders, b.shaders) ||
      !same_table(a.lights, b.lights) || a.viewports.size() != b.viewports.size() ||
      a.unsupported.size() != b.unsupported.size()) return false;
  for (const auto &av : a.viewports) {
    const auto *bv = find_row(b.viewports, av.id);
    if (!bv) return false;
    if (av.id == holder) {
      auto copy = *bv;
      drawing_fields(copy, av);
      if (!same(copy, *bv)) return false;
    } else if (!same(av, *bv)) return false;
  }
  return std::equal(a.unsupported.begin(), a.unsupported.end(), b.unsupported.begin(),
                    [](const auto &x, const auto &y) {
    return x.item == y.item && x.op == y.op && x.reason == y.reason;
  });
}

template <class Table>
void allocate_all(const Table &table, IdMaps &maps, OnceTable kind, const Allocate &allocate, Id except = 0) {
  auto &map = ids_for(maps, kind);
  for (const auto &row : table) {
    if (row.id != except && !map.count(row.id)) map.emplace(row.id, allocate(kind));
  }
}

template <class Table>
void collisions(const Table &baseline, const Table &live, IdMaps &needed, OnceTable kind) {
  auto &map = ids_for(needed, kind);
  for (const auto &row : baseline) {
    const auto *now = find_row(live, row.id);
    if (now && !same(row, *now)) map.try_emplace(row.id, 0);
  }
}

bool moved(const IdMaps &maps, OnceTable table, Id id) {
  return ids_for(maps, table).count(id) != 0;
}

bool moved_params(const auto &params, const IdMaps &maps) {
  return std::any_of(params.begin(), params.end(), [&](const auto &p) {
    return p.has_tex && moved(maps, OnceTable::Texture, p.tex);
  });
}

// Resource aliases propagate up resource references before any allocation. An unchanged
// material or proxy cannot retain its live ID if the copy has to point to an older input.
void resource_ids(Id holder, const Captured &drawing, const Captured &current, IdMaps &maps,
                  const Allocate &allocate) {
  const auto &base = drawing.state;
  const auto &live = current.state;
  collisions(base.textures, live.textures, maps, OnceTable::Texture);
  for (const auto &t : base.textures) {
    if (t.kind == TextureKind::Viewport && t.viewport == holder) ids_for(maps, OnceTable::Texture).erase(t.id);
  }
  const auto pending_map = [](const Captured &c, Id id) -> OncePendingMap {
    for (const auto &map : c.once_pending_maps) if (map.texture == id) return map;
    return {id, 0, 0};
  };
  if (!drawing.once_pending_maps.empty() || !current.once_pending_maps.empty()) {
    for (const auto &texture : base.textures) {
      if (live.textures.find(texture.id) && pending_map(drawing, texture.id) != pending_map(current, texture.id))
        ids_for(maps, OnceTable::Texture).try_emplace(texture.id, 0);
    }
  }
  collisions(base.meshes, live.meshes, maps, OnceTable::Mesh);
  collisions(base.skeletons, live.skeletons, maps, OnceTable::Skeleton);
  collisions(base.multimeshes, live.multimeshes, maps, OnceTable::Multimesh);
  collisions(base.materials, live.materials, maps, OnceTable::Material);
  collisions(base.shaders, live.shaders, maps, OnceTable::Shader);
  bool changed;
  do {
    changed = false;
    const auto mark = [&](OnceTable table, Id id) {
      changed |= ids_for(maps, table).try_emplace(id, 0).second;
    };
    for (const auto &t : base.textures) {
      if ((t.kind == TextureKind::Viewport && moved(maps, OnceTable::Viewport, t.viewport)) ||
          (t.has_target && moved(maps, OnceTable::Texture, t.target)) ||
          (t.has_canvas && ((t.canvas.has_diffuse && moved(maps, OnceTable::Texture, t.canvas.diffuse)) ||
                           (t.canvas.has_maps && (moved(maps, OnceTable::Texture, t.canvas.normal) ||
                                                  moved(maps, OnceTable::Texture, t.canvas.specular)))))) {
        mark(OnceTable::Texture, t.id);
      }
    }
    for (const auto &map : drawing.once_pending_maps) {
      if (moved(maps, OnceTable::Texture, map.normal) || moved(maps, OnceTable::Texture, map.specular))
        mark(OnceTable::Texture, map.texture);
    }
    for (const auto &s : base.shaders) {
      for (const auto &ref : s.default_textures) {
        if (moved(maps, OnceTable::Texture, ref.tex)) mark(OnceTable::Shader, s.id);
      }
    }
    for (const auto &m : base.materials) {
      if ((m.has_shader && moved(maps, OnceTable::Shader, m.shader)) || moved_params(m.params, maps)) {
        mark(OnceTable::Material, m.id);
      }
    }
    for (const auto &mm : base.multimeshes) {
      if (mm.has_mesh && moved(maps, OnceTable::Mesh, mm.mesh)) mark(OnceTable::Multimesh, mm.id);
    }
  } while (changed);
  for (std::size_t i = 0; i < maps.size(); ++i) {
    for (auto &[original, alias] : maps[i]) {
      if (!alias) alias = allocate(static_cast<OnceTable>(i));
    }
  }
}

void rename_param(Param &p, const IdMaps &maps) {
  if (p.has_tex) p.tex = renamed(maps, OnceTable::Texture, p.tex);
}

// Maintain the mirror's published name index for only the rows inserted or replaced.
void adjust_name(Captured &out, const std::string &hash, std::uint64_t bytes, NameKind kind, int delta) {
  const auto *found = out.names.find_entry(hash);
  const NameCount before = found ? found->second : NameCount{};
  auto count = before;
  if (!count.main && !count.variant) count.payload_bytes = bytes;
  const auto adjust = [delta](std::uint32_t &slot) {
    if (delta > 0) ++slot;
    else --slot;
  };
  adjust(kind == NameKind::Variant ? count.variant : count.main);
  if (kind == NameKind::AstcProof) adjust(count.astc_proof);
  if (count.payload_bytes <= out.names_inline_max) {
    out.inline_count += (count.main != 0) - (before.main != 0);
    out.inline_count_without_astc += (count.main > count.astc_proof) - (before.main > before.astc_proof);
    out.inline_count_variants += (count.main != 0 || count.variant != 0) -
                                 (before.main != 0 || before.variant != 0);
  }
  if (count.main || count.variant) out.names.set(hash, count);
  else out.names.erase(hash);
}

std::uint64_t keyed_bytes(const MeshEntry &mesh) {
  std::uint64_t bytes = 0;
  for (const auto &surface : mesh.surfaces) if (surface.hash_is_key) bytes += surface.payload_bytes;
  return bytes;
}

template <class T>
void adjust_resource_index(Captured &out, const T &row, int delta) {
  if constexpr (std::is_same_v<T, MeshEntry>) {
    if (delta > 0) out.keyed_bytes += keyed_bytes(row);
    else out.keyed_bytes -= keyed_bytes(row);
    out.keyed_surfaces = out.keyed_bytes != 0;
  }
  if (!out.names_valid) return;
  const auto add = [&](const std::string &hash, std::uint64_t bytes, NameKind kind) {
    adjust_name(out, hash, bytes, kind, delta);
  };
  if constexpr (std::is_same_v<T, TextureEntry>) texture_entry_names(row, add);
  if constexpr (std::is_same_v<T, MeshEntry>) mesh_entry_names(row, add);
  if constexpr (std::is_same_v<T, ShaderEntry>) shader_entry_names(row, add);
}

template <class Table, class T>
void publish_resource(Captured &captured, Table &copy, const Table &previous, Table &live, T row) {
  if constexpr (requires { live.find_ptr(row.id); }) {
    const auto *existing = live.find_ptr(row.id);
    if (existing && same(row, **existing)) {
      copy.set(*existing);
      return;
    }
  }
  if constexpr (requires { row.version; }) {
    if (const auto *old = find_row(previous, row.id)) {
      row.version = old->version;
      if constexpr (std::is_same_v<T, TextureEntry>) {
        auto before = *old;
        before.pending_astc = row.pending_astc;
        before.pending_astc4096 = row.pending_astc4096;
        before.variants = row.variants;
        if (!same(row, before)) ++row.version;
      } else if (!same(row, *old)) {
        ++row.version;
      }
    }
  }
  if constexpr (requires { live.find_ptr(row.id); }) {
    const auto *existing = live.find_ptr(row.id);
    if (existing && same(row, **existing)) {
      copy.set(*existing);
      return;
    }
    if (existing) adjust_resource_index(captured, **existing, -1);
    adjust_resource_index(captured, row, 1);
    const auto *old = previous.find_ptr(row.id);
    auto entry = old && same(row, **old) ? *old : std::make_shared<const T>(std::move(row));
    copy.set(entry);
    live.set(std::move(entry));
  } else {
    if (const auto *existing = find_row(live, row.id); !existing || !same(row, *existing)) {
      add_row(live, row);
    }
    add_row(copy, std::move(row));
  }
}

template <class Table>
void rename_children(std::vector<Id> &children, const Table &reached, const IdMaps &maps) {
  std::erase_if(children, [&](Id id) { return !find_row(reached, id); });
  for (Id &id : children) id = renamed(maps, OnceTable::Item, id);
}

void rename_rows(ViewportEntry &vp, const IdMaps &maps) {
  for (auto &r : vp.canvases) r.canvas = renamed(maps, OnceTable::Canvas, r.canvas);
}

bool once_mode(const ViewportEntry &v) {
  return v.update == ViewportUpdate::Once || v.update == ViewportUpdate::Disabled;
}

// A new drawing of this viewport was asked for and is not recorded yet.
bool drawing_due(const ViewportEntry &v, std::uint64_t honoured) {
  return once_mode(v) && v.once_seq > honoured && v.active && v.size_w > 1 && v.size_h > 1;
}

}  // namespace

void OnceHold::release(Track &track) {
  if (track.engaged) {
    ++counters_.released;
    ++budget_generation_;
  }
  track.drawing.reset();
  track.reached.reset();
  track.drawing_order.clear();
  track.engaged = false;
  track.ids = {};
  track.previous_copy = {};
}

void OnceHold::give_up() {
  ++budget_generation_;
  for (auto &[id, track] : tracks_) {
    if (track.engaged || track.drawing || track.reached) ++counters_.given_up;
    release(track);
  }
  particles_.clear();
  reads_time_ = false;
}

namespace {

// Rebuild pending positions after a table projection; a position is never an identity.
using PendingById = std::map<Id, PendingTexture>;
PendingById pending_by_id(const Captured &captured) {
  PendingById result;
  for (const auto &p : captured.pending) {
    result.emplace(captured.state.textures[p.index].id, p);
  }
  return result;
}

void set_pending(Captured &captured, PendingById pending) {
  captured.pending.clear();
  for (auto &[id, p] : pending) {
    if (!captured.state.textures.find(id)) continue;
    p.index = captured.state.textures.index_of(id);
    captured.pending.push_back(std::move(p));
  }
}

// Only the bodies of reachable entries survive trimming. Dynamic surface backing
// is retained even though it is not part of the HTTP name set.
void retain_bodies(Captured &out, const Captured &source) {
  const auto add = [&](const std::string &hash, std::uint64_t, NameKind) {
    const auto it = source.payloads.find(hash);
    if (it != source.payloads.end()) {
      out.payloads.emplace(hash, it->second);
      if (out.dynamic_only.erase(hash)) {
        // The payload may already be in serving_source, so its promotion alone
        // would be invisible to serving_payloads' map difference.
        out.serving_map.set(hash, it->second);
      }
    }
  };
  for (const auto &t : source.state.textures) texture_entry_names(t, add);
  for (const auto &m : source.state.meshes) {
    mesh_entry_names(m, add);
    if (m.dynamic) {
      for (const auto &surface : m.surfaces) {
        if (surface.hash_is_key) continue;
        const auto it = source.payloads.find(surface.hash);
        if (it != source.payloads.end() && !out.payloads.count(surface.hash)) {
          if (out.dynamic_only.empty()) {
            out.serving_source = out.payloads;
            out.serving_map = out.payloads;
          }
          out.payloads.emplace(surface.hash, it->second);
          out.dynamic_only.emplace(surface.hash, true);
        }
      }
    }
  }
  for (const auto &sh : source.state.shaders) shader_entry_names(sh, add);

}

// Compression is delivery metadata for a decoded image, not a new drawing.
void refresh_variants(Captured &retained, const Captured &live) {
  for (std::size_t i = 0; i < retained.state.textures.size(); ++i) {
    const auto &old = retained.state.textures[i];
    if (old.kind != TextureKind::Image || old.status != TextureStatus::Ok || !old.has_hash) continue;
    const auto *now = live.state.textures.find(old.id);
    const bool same_image = now && now->status == TextureStatus::Ok && now->kind == old.kind &&
                            now->version == old.version && now->hash == old.hash;
    if (same_image) {
      if (same(old, *now)) continue;
      auto updated = old;
      updated.pending_astc = now->pending_astc;
      updated.pending_astc4096 = now->pending_astc4096;
      updated.variants = now->variants;
      texture_entry_names(updated, [&](const std::string &hash, std::uint64_t, NameKind) {
        const auto body = live.payloads.find(hash);
        if (body != live.payloads.end()) retained.payloads.emplace(hash, body->second);
      });
      if (!same(old, updated)) retained.state.textures.set(std::move(updated));
    } else if (old.pending_astc || old.pending_astc4096) {
      auto updated = old;
      updated.pending_astc = updated.pending_astc4096 = false;
      retained.state.textures.set(std::move(updated));
    }
  }
}

void resolve_retained(Captured &drawing, const Captured &live, const OnceHold::Resolve &resolve) {
  std::vector<PendingTexture> same_pending;
  std::vector<OncePendingTexture> same_publish;
  std::erase_if(drawing.pending, [&](const PendingTexture &p) {
    const Id id = drawing.state.textures[p.index].id;
    const auto same_job = [&](const PendingTexture &other) {
      return live.state.textures[other.index].id == id && other.job == p.job;
    };
    if (std::none_of(live.pending.begin(), live.pending.end(), same_job)) return false;
    same_pending.push_back(p);
    return true;
  });
  std::erase_if(drawing.once_pending, [&](const OncePendingTexture &p) {
    const auto same_job = [&](const OncePendingTexture &other) {
      return other.ready.id == p.ready.id && other.pending.job == p.pending.job;
    };
    if (std::none_of(live.once_pending.begin(), live.once_pending.end(), same_job)) return false;
    same_publish.push_back(p);
    return true;
  });
  resolve(drawing);
  drawing.pending.insert(drawing.pending.end(), same_pending.begin(), same_pending.end());
  drawing.once_pending.insert(drawing.once_pending.end(), same_publish.begin(), same_publish.end());
}

Captured trim_drawing(const Captured &drawing, Id holder) {
  Captured result;
  result.state = Reach(drawing.state, &drawing).from(holder);
  for (const auto &map : drawing.once_pending_maps) {
    if (result.state.textures.find(map.texture)) result.once_pending_maps.push_back(map);
  }
  for (const auto &light : drawing.once_pending_lights) {
    if (result.state.canvases.find(light.canvas)) result.once_pending_lights.push_back(light);
  }
  result.generated_demand = drawing.generated_demand;
  // Share only for the duration of the body selection, then discard the full map.
  Captured selected;
  selected.state = result.state;
  selected.payloads = drawing.payloads;
  retain_bodies(result, selected);
  for (const auto &mesh : result.state.meshes) result.keyed_bytes += keyed_bytes(mesh);
  result.keyed_surfaces = result.keyed_bytes != 0;
  set_pending(result, pending_by_id(drawing));
  for (const auto &p : drawing.once_pending) {
    if (result.state.textures.find(p.ready.id)) result.once_pending.push_back(p);
  }
  return result;
}

}  // namespace

bool OnceHold::prepare(const std::vector<ViewportEntry> &viewports) {
  drawn_.clear();
  for (auto it = tracks_.begin(); it != tracks_.end();) {
    if (find_row(viewports, it->first)) {
      ++it;
    } else {
      release(it->second);
      it = tracks_.erase(it);
    }
  }
  for (const auto &v : viewports) {
    auto it = tracks_.find(v.id);
    if (it == tracks_.end()) {
      if (!v.once_seq) continue;
      it = tracks_.try_emplace(v.id).first;
    }
    auto &track = it->second;
    const auto *base = track.drawing ? find_row(track.drawing->state.viewports, v.id) :
                       track.reached ? find_row(track.reached->state.viewports, v.id) : nullptr;
    if ((base && target_changed(*base, v)) || !once_mode(v) || v.clear != ViewportClear::Always) {
      release(track);
    }
    if (drawing_due(v, track.honoured)) {
      release(track);
      track.honoured = v.once_seq;
      if (v.clear == ViewportClear::Always) {
        drawn_.push_back(v.id);
        ++counters_.drawings;
      }
    } else if (!once_mode(v)) {
      track.honoured = v.once_seq;
    }
  }
  particles_.clear();
  reads_time_ = false;
  for (auto &[id, track] : tracks_) {
    if (track.drawing) {
      track.reached = trim_drawing(*track.drawing, id);
      track.drawing_order = drawing_order(track.drawing->state.viewports);
      std::erase_if(track.drawing_order, [&](Id v) {
        return !find_row(track.reached->state.viewports, v);
      });
      track.drawing.reset();
    }
    if (!track.reached) continue;
    for (const auto &item : track.reached->state.items) {
      for (const auto &cmd : item.commands) {
        if (cmd.kind == CommandKind::AddParticles) particles_.insert(cmd.particles);
      }
    }
    for (const auto &shader : track.reached->state.shaders) {
      if (std::find(shader.uses.begin(), shader.uses.end(), ShaderUse::Time) != shader.uses.end()) {
        reads_time_ = true;
      }
    }
  }
  return !drawn_.empty();
}

OnceHold::IdCounts OnceHold::reservation_counts() const {
  IdCounts counts{};
  for (const auto &[id, track] : tracks_) {
    if (!track.reached) continue;
    const auto &drawing = *track.reached;
    const auto &base = drawing.state;
    const auto add = [&](OnceTable kind, std::size_t size) {
      const auto i = static_cast<std::size_t>(kind);
      // Every assigned alias persists until release. Pending lights can move into
      // the ready table during projection; count both tables here.
      counts[i] += static_cast<Id>(size - track.ids[i].size());
    };
    add(OnceTable::Canvas, base.canvases.size());
    add(OnceTable::Item, base.items.size());
    add(OnceTable::Light, base.lights.size() + drawing.once_pending_lights.size());
    add(OnceTable::Viewport, base.viewports.size() - 1);
    add(OnceTable::Texture, base.textures.size());
    add(OnceTable::Mesh, base.meshes.size());
    add(OnceTable::Skeleton, base.skeletons.size());
    add(OnceTable::Multimesh, base.multimeshes.size());
    add(OnceTable::Material, base.materials.size());
    add(OnceTable::Shader, base.shaders.size());
  }
  return counts;
}

void OnceHold::project(Snapshot &state, const Allocate &allocate) {
  Captured captured;
  captured.state = std::move(state);
  prepare(captured.state.viewports);
  project(captured, allocate, [](Captured &) {});
  state = std::move(captured.state);
}

bool OnceHold::project(Captured &captured, const Allocate &allocate, const Resolve &resolve) {
  Snapshot &state = captured.state;
  const auto engaged_before = counters_.engaged;
  const auto released_before = counters_.released;
  for (auto &[id, track] : tracks_) {
    const auto *live = track.reached ? find_row(state.viewports, id) : nullptr;
    // Another thread asked for a new drawing after prepare read the viewports.
    // Old inputs under the new sequence would stay with every viewer.
    if (live && drawing_due(*live, track.honoured)) release(track);
    if (live && track.reached) {
      resolve_retained(*track.reached, captured, resolve);
      refresh_variants(*track.reached, captured);
    }
  }
  std::set<Id> visited;
  const auto visit = [&](const auto &self, Id id) -> void {
    auto it = tracks_.find(id);
    if (it == tracks_.end() || !it->second.reached || !find_row(state.viewports, id) ||
        !visited.insert(id).second) return;
    // An outer drawing samples a held inner viewport as published by that holder.
    for (const auto &inner : it->second.reached->state.viewports) {
      if (inner.id != id) self(self, inner.id);
    }
    apply(id, it->second, captured, allocate);
  };
  for (const auto &[id, track] : tracks_) visit(visit, id);
  if (captured.once_unprojected) sort_diagnostics(state);
  if (!drawn_.empty()) {
    auto drawing = std::make_shared<Captured>(captured);
    drawing->once_unprojected.reset();
    for (Id id : drawn_) {
      auto &track = tracks_.at(id);
      // Failures are sticky and name rows that the live state lacks as well.
      if (!find_row(state.viewports, id)) continue;
      if (drawing->once_incomplete) {
        const auto reached = Reach(state, drawing.get()).from(id);
        const auto &pending = *drawing->once_incomplete;
        const auto intersects = [](const auto &ids, const auto &table) {
          return std::any_of(ids.begin(), ids.end(), [&](Id key) { return table.find(key); });
        };
        if (intersects(pending.items, reached.items) || intersects(pending.textures, reached.textures) ||
            intersects(pending.materials, reached.materials) || intersects(pending.shaders, reached.shaders) ||
            intersects(pending.canvases, reached.canvases)) continue;
      }
      track.drawing = drawing;
    }
    drawn_.clear();
  }
  return counters_.engaged != engaged_before || counters_.released != released_before;
}

std::vector<const Captured *> OnceHold::retained() const {
  std::vector<const Captured *> result;
  for (const auto &[id, track] : tracks_) {
    if (track.drawing) result.push_back(track.drawing.get());
    if (track.reached) result.push_back(&*track.reached);
  }
  return result;
}

bool OnceHold::engaged() const {
  for (const auto &[id, track] : tracks_) if (track.engaged) return true;
  return false;
}

void OnceHold::clear() {
  for (auto &[id, track] : tracks_) release(track);
  tracks_.clear();
  drawn_.clear();
  particles_.clear();
  reads_time_ = false;
}

void OnceHold::apply(Id holder, Track &track, Captured &captured, const Allocate &allocate) {
  auto &state = captured.state;
  if (!track.engaged) {
    const auto live = Reach(state, &captured).from(holder);
    bool same_order = true;
    if (track.reached->state.viewports.size() > 1) {
      auto order = drawing_order(state.viewports);
      if (std::find(order.begin(), order.end(), holder) != order.end()) {
        std::erase_if(order, [&](Id id) { return !find_row(track.reached->state.viewports, id); });
        same_order = order == track.drawing_order;
      }
    }
    if (same_order && same_reach(holder, track.reached->state, live)) {
      std::vector<OncePendingMap> maps;
      std::vector<PointLightEntry> lights;
      for (const auto &map : captured.once_pending_maps)
        if (live.textures.find(map.texture)) maps.push_back(map);
      for (const auto &light : captured.once_pending_lights)
        if (live.canvases.find(light.canvas)) lights.push_back(light);
      if (maps == track.reached->once_pending_maps && same_table(lights, track.reached->once_pending_lights)) return;
    }
    track.engaged = true;
    ++counters_.engaged;
  }
  project_copy(holder, track, captured, allocate);
}

void OnceHold::project_copy(Id holder, Track &track, Captured &captured, const Allocate &allocate) {
  if (!captured.once_unprojected) {
    captured.once_unprojected = std::make_shared<const Captured>(captured);
    captured.once_budget_generation = budget_generation_;
  }
  auto &state = captured.state;
  const Snapshot &base = track.reached->state;
  if (captured.once_shader_time && !state.shader_time) {
    for (const auto &shader : base.shaders) {
      if (shader.status == ShaderStatus::Ok &&
          std::find(shader.uses.begin(), shader.uses.end(), ShaderUse::Time) != shader.uses.end()) {
        state.shader_time = captured.once_shader_time;
        break;
      }
    }
  }
  auto pending = pending_by_id(captured);
  IdMaps &maps = track.ids;
  allocate_all(base.canvases, maps, OnceTable::Canvas, allocate);
  allocate_all(base.items, maps, OnceTable::Item, allocate);
  auto all_lights = base.lights;
  for (const auto &light : track.reached->once_pending_lights) add_row(all_lights, light);
  allocate_all(all_lights, maps, OnceTable::Light, allocate);
  allocate_all(base.viewports, maps, OnceTable::Viewport, allocate, holder);
  resource_ids(holder, *track.reached, captured, maps, allocate);
  Snapshot copy;
  for (auto texture : base.textures) {
    if (texture.kind == TextureKind::Viewport && texture.viewport == holder) continue;
    texture.id = renamed(maps, OnceTable::Texture, texture.id);
    if (texture.kind == TextureKind::Viewport) texture.viewport = renamed(maps, OnceTable::Viewport, texture.viewport);
    if (texture.has_target) texture.target = renamed(maps, OnceTable::Texture, texture.target);
    if (texture.has_canvas) {
      texture.canvas.diffuse = renamed(maps, OnceTable::Texture, texture.canvas.diffuse);
      texture.canvas.normal = renamed(maps, OnceTable::Texture, texture.canvas.normal);
      texture.canvas.specular = renamed(maps, OnceTable::Texture, texture.canvas.specular);
    }
    publish_resource(captured, copy.textures, track.previous_copy.textures, state.textures, std::move(texture));
  }
  for (auto mesh : base.meshes) {
    mesh.id = renamed(maps, OnceTable::Mesh, mesh.id);
    publish_resource(captured, copy.meshes, track.previous_copy.meshes, state.meshes, std::move(mesh));
  }
  for (auto sk : base.skeletons) {
    sk.id = renamed(maps, OnceTable::Skeleton, sk.id);
    publish_resource(captured, copy.skeletons, track.previous_copy.skeletons, state.skeletons, std::move(sk));
  }
  for (auto mm : base.multimeshes) {
    mm.id = renamed(maps, OnceTable::Multimesh, mm.id);
    if (mm.has_mesh) mm.mesh = renamed(maps, OnceTable::Mesh, mm.mesh);
    publish_resource(captured, copy.multimeshes, track.previous_copy.multimeshes, state.multimeshes, std::move(mm));
  }
  for (auto shader : base.shaders) {
    shader.id = renamed(maps, OnceTable::Shader, shader.id);
    for (auto &ref : shader.default_textures) ref.tex = renamed(maps, OnceTable::Texture, ref.tex);
    publish_resource(captured, copy.shaders, track.previous_copy.shaders, state.shaders, std::move(shader));
  }
  for (auto material : base.materials) {
    material.id = renamed(maps, OnceTable::Material, material.id);
    if (material.has_shader) material.shader = renamed(maps, OnceTable::Shader, material.shader);
    for (std::size_t i = 0; i < material.params.size(); ++i) {
      auto p = material.params[i];
      if (p.has_tex && moved(maps, OnceTable::Texture, p.tex)) {
        rename_param(p, maps);
        material.params.replace(i, std::move(p));
      }
    }
    publish_resource(captured, copy.materials, track.previous_copy.materials, state.materials, std::move(material));
  }
  for (auto canvas : base.canvases) {
    canvas.id = renamed(maps, OnceTable::Canvas, canvas.id);
    // The root's world can be sampled by a viewport, but its copy is a private canvas.
    canvas.role = CanvasRole::None;
    canvas.attached = false;
    rename_children(canvas.items, base.items, maps);
    publish_resource(captured, copy.canvases, track.previous_copy.canvases, state.canvases, std::move(canvas));
  }
  for (auto item : base.items) {
    item.id = renamed(maps, OnceTable::Item, item.id);
    if (item.parent.kind == ParentKind::Canvas) item.parent.id = renamed(maps, OnceTable::Canvas, item.parent.id);
    if (item.parent.kind == ParentKind::Item) item.parent.id = renamed(maps, OnceTable::Item, item.parent.id);
    rename_children(item.children, base.items, maps);
    if (item.has_material) item.material = renamed(maps, OnceTable::Material, item.material);
    item.skeleton = renamed(maps, OnceTable::Skeleton, item.skeleton);
    for (auto &p : item.instance_params) rename_param(p, maps);
    if (std::any_of(item.commands.begin(), item.commands.end(), [&](const Command &cmd) {
          return cmd.kind == CommandKind::AddParticles && !find_row(state.particles, cmd.particles);
        })) {
      auto commands = item.commands.vector();
      std::erase_if(commands, [&](const Command &cmd) {
        return cmd.kind == CommandKind::AddParticles && !find_row(state.particles, cmd.particles);
      });
      item.commands = std::move(commands);
      ++item.content_version;
    }
    for (std::size_t i = 0; i < item.commands.size(); ++i) {
      auto cmd = item.commands[i];
      if (cmd.kind == CommandKind::AddParticles) {
        particles_.insert(cmd.particles);
        const auto *emitter = find_row(state.particles, cmd.particles);
        if (emitter && emitter->status == ParticlesStatus::Unsupported) {
          const auto exists = [&](const UnsupportedRef &ref) {
            return ref.has_item && ref.item == item.id && ref.reason == UnsupportedReason::UnsupportedParticles;
          };
          if (std::none_of(state.unsupported.begin(), state.unsupported.end(), exists)) {
            UnsupportedRef ref;
            ref.has_item = true;
            ref.item = item.id;
            ref.op = "canvas_item_add_particles";
            ref.reason = UnsupportedReason::UnsupportedParticles;
            state.unsupported.push_back(std::move(ref));
          }
        }
      }
      const Id tex = renamed(maps, OnceTable::Texture, cmd.tex);
      const Id mesh = renamed(maps, OnceTable::Mesh, cmd.mesh);
      const Id mm = renamed(maps, OnceTable::Multimesh, cmd.multimesh);
      if (tex != cmd.tex || mesh != cmd.mesh || mm != cmd.multimesh) {
        cmd.tex = tex;
        cmd.mesh = mesh;
        cmd.multimesh = mm;
        item.commands.replace(i, std::move(cmd));
      }
    }
    if (const auto *old = track.previous_copy.items.find(item.id)) {
      item.content_version = old->content_version;
      if (!item.commands.shares(old->commands) &&
          !command_lists_equal_bits(item.commands.vector(), old->commands.vector())) ++item.content_version;
    }
    publish_resource(captured, copy.items, track.previous_copy.items, state.items, std::move(item));
  }
  std::uint32_t next_light_order = 0;
  for (const auto &light : state.lights) next_light_order = std::max(next_light_order, light.order + 1);
  const auto first_light_order = next_light_order;
  auto lights = base.lights;
  std::sort(lights.begin(), lights.end(), [](const auto &a, const auto &b) { return a.order < b.order; });
  for (auto light : lights) {
    light.order = next_light_order++;
    light.id = renamed(maps, OnceTable::Light, light.id);
    light.canvas = renamed(maps, OnceTable::Canvas, light.canvas);
    light.texture = renamed(maps, OnceTable::Texture, light.texture);
    add_row(state.lights, std::move(light));
  }
  // A chain of descendants goes before the holder regardless of its live depth
  // or activation sequence. The viewports drawn later are roots in drawing order.
  std::map<Id, Id> earlier_parents;
  std::map<Id, std::uint64_t> later_sequences;
  const auto holder_order = std::find(track.drawing_order.begin(), track.drawing_order.end(), holder);
  if (holder_order != track.drawing_order.end()) {
    Id parent = holder;
    for (auto it = std::make_reverse_iterator(holder_order); it != track.drawing_order.rend(); ++it) {
      earlier_parents.emplace(*it, parent);
      parent = *it;
    }
    auto seq = find_row(state.viewports, holder)->active_seq;
    for (auto it = std::next(holder_order); it != track.drawing_order.end(); ++it) {
      later_sequences.emplace(*it, ++seq);
    }
  }
  for (auto viewport : base.viewports) {
    if (viewport.id == holder) {
      auto live = *find_row(state.viewports, holder);
      drawing_fields(live, viewport);
      rename_rows(live, maps);
      add_row(state.viewports, std::move(live));
    } else {
      const Id original = viewport.id;
      viewport.id = renamed(maps, OnceTable::Viewport, original);
      const auto parent = earlier_parents.find(original);
      const auto seq = later_sequences.find(original);
      viewport.active = parent != earlier_parents.end() || seq != later_sequences.end();
      viewport.has_parent = parent != earlier_parents.end();
      viewport.parent = viewport.has_parent ? renamed(maps, OnceTable::Viewport, parent->second) : 0;
      if (seq != later_sequences.end()) viewport.active_seq = seq->second;
      viewport.update = ViewportUpdate::Once;
      viewport.once_seq = 1;
      rename_rows(viewport, maps);
      add_row(state.viewports, std::move(viewport));
    }
  }
  for (auto ref : base.unsupported) {
    if (ref.reason == UnsupportedReason::DrawIndexTie || ref.reason == UnsupportedReason::UnsupportedParticles) continue;
    ref.item = renamed(maps, OnceTable::Item, ref.item);
    if (ref.reason == UnsupportedReason::UnsupportedTexture && ref.op == "canvas_item_add_particles") {
      const auto *item = state.items.find(ref.item);
      if (!item || std::none_of(item->commands.begin(), item->commands.end(), [&](const Command &cmd) {
            return cmd.kind == CommandKind::AddParticles && cmd.has_tex && draw_texture_unsupported(state, cmd.tex);
          })) continue;
    }
    state.unsupported.push_back(std::move(ref));
  }
  // A draw-index tie is a property of siblings in the published table. Masked
  // or hidden siblings and forgotten emitter commands may have disappeared.
  const auto ties = [&](const std::vector<Id> &children) {
    std::map<std::int32_t, std::pair<Id, unsigned>> drawing;
    for (Id child : children) {
      const auto *item = state.items.find(child);
      if (!item || (item->commands.empty() && item->children.empty())) continue;
      auto &[first, count] = drawing[item->draw_index];
      if (count++ == 0 || child < first) first = child;
    }
    for (const auto &[index, group] : drawing) {
      if (group.second < 2) continue;
      UnsupportedRef ref;
      ref.has_item = true;
      ref.item = group.first;
      ref.op = "canvas_item_set_draw_index";
      ref.reason = UnsupportedReason::DrawIndexTie;
      state.unsupported.push_back(std::move(ref));
    }
  };
  for (const auto &canvas : base.canvases) {
    ties(state.canvases.find(renamed(maps, OnceTable::Canvas, canvas.id))->items);
  }
  for (const auto &item : copy.items) ties(item.children);
  for (const auto &[id, p] : pending_by_id(*track.reached)) {
    const Id alias = renamed(maps, OnceTable::Texture, id);
    pending.emplace(alias, p);
    // HoldBack never publishes an unresolved image. Its first settled row
    // must use the drawing's version, including when the live image is gone.
    copy.textures.erase(alias);
  }
  set_pending(captured, std::move(pending));
  for (auto p : track.reached->once_pending) {
    p.ready.id = renamed(maps, OnceTable::Texture, p.ready.id);
    if (std::none_of(captured.once_pending.begin(), captured.once_pending.end(),
                     [&](const auto &old) { return old.ready.id == p.ready.id; }))
      captured.once_pending.push_back(std::move(p));
  }
  for (auto map : track.reached->once_pending_maps) {
    map.texture = renamed(maps, OnceTable::Texture, map.texture);
    map.normal = renamed(maps, OnceTable::Texture, map.normal);
    map.specular = renamed(maps, OnceTable::Texture, map.specular);
    if (std::find(captured.once_pending_maps.begin(), captured.once_pending_maps.end(), map) ==
        captured.once_pending_maps.end()) captured.once_pending_maps.push_back(map);
  }
  for (auto light : track.reached->once_pending_lights) {
    light.id = renamed(maps, OnceTable::Light, light.id);
    light.canvas = renamed(maps, OnceTable::Canvas, light.canvas);
    light.texture = renamed(maps, OnceTable::Texture, light.texture);
    light.order = first_light_order + static_cast<std::uint32_t>(
        std::count_if(lights.begin(), lights.end(), [&](const auto &row) { return row.order < light.order; }));
    captured.once_pending_lights.push_back(std::move(light));
  }
  retain_bodies(captured, *track.reached);
  track.previous_copy = std::move(copy);
}

}  // namespace grc::rs
