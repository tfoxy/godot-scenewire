#include "rs2_diff.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <utility>

namespace grc {
namespace rs2 {

namespace {

bool floats_equal_bits(float a, float b) {
  std::uint32_t ba = 0;
  std::uint32_t bb = 0;
  std::memcpy(&ba, &a, sizeof(ba));
  std::memcpy(&bb, &b, sizeof(bb));
  return ba == bb;
}

template <typename Arr>
bool arrays_equal_bits(const Arr &a, const Arr &b) {
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (!floats_equal_bits(a[i], b[i])) {
      return false;
    }
  }
  return true;
}

// new at /5: param_f64 carries float64 (double), not float32, so Param values need their own
// bit-exact comparison (Float64 keeps FLOAT (a double) and INT exact).
bool doubles_equal_bits(double a, double b) {
  std::uint64_t ba = 0;
  std::uint64_t bb = 0;
  std::memcpy(&ba, &a, sizeof(ba));
  std::memcpy(&bb, &b, sizeof(bb));
  return ba == bb;
}

bool double_vectors_equal_bits(const std::vector<double> &a, const std::vector<double> &b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (!doubles_equal_bits(a[i], b[i])) {
      return false;
    }
  }
  return true;
}

// render-stream.md "Shaders and materials": every JSON field of a <param> participates, plus
// its floats (bit-exact).
bool param_equal(const Param &a, const Param &b) {
  if (a.name != b.name || a.type != b.type || a.n != b.n || a.has_tex != b.has_tex) {
    return false;
  }
  if (a.has_tex && a.tex != b.tex) {
    return false;
  }
  return double_vectors_equal_bits(a.floats, b.floats);
}

bool params_equal(const std::vector<Param> &a, const std::vector<Param> &b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (!param_equal(a[i], b[i])) {
      return false;
    }
  }
  return true;
}

bool params_equal(const SharedVector<Param> &a, const SharedVector<Param> &b) {
  // P3-CAP: an entry the mirror republished unchanged shares its parameters with the base.
  return a.shares(b) || params_equal(a.vector(), b.vector());
}

// render-stream.md "Transaction record", unchanged at /2: "An entry differs when any JSON
// value or any of its block floats differs; floats compare by their 32-bit pattern. `commands`
// do not take part in the comparison; `content_version` stands for them." texture_filter/
// texture_repeat are new JSON fields that participate like any other.
// material, use_parent_material and instance_params are item state, never part of
// content_version, so they participate here unconditionally, exactly like texture_filter/
// texture_repeat, never exempted by a content_version match the way `commands` is.
//
// Canvas groups and back-buffer copies participate in item equality.
bool canvas_group_equal(const CanvasGroupState &a, const CanvasGroupState &b) {
  if (a.mode != b.mode) {
    return false;
  }
  if (a.mode == CanvasGroupMode::Disabled) {
    return true;  // null: the engine keeps none of a disabled call's arguments
  }
  return a.fit_empty == b.fit_empty && a.blur_mipmaps == b.blur_mipmaps &&
         arrays_equal_bits(std::array<float, 2>{a.clear_margin, a.fit_margin},
                           std::array<float, 2>{b.clear_margin, b.fit_margin});
}

bool backbuffer_state_equal(const ItemState &a, const ItemState &b) {
  if (!canvas_group_equal(a.canvas_group, b.canvas_group) ||
      a.copy_to_backbuffer != b.copy_to_backbuffer) {
    return false;
  }
  return !a.copy_to_backbuffer ||
         arrays_equal_bits(a.copy_to_backbuffer_rect, b.copy_to_backbuffer_rect);
}

bool item_state_equal(const ItemState &a, const ItemState &b) {
  if (!backbuffer_state_equal(a, b)) {
    return false;
  }
  if (a.skeleton != b.skeleton || a.light_mask != b.light_mask) return false;
  if (a.use_identity_transform != b.use_identity_transform) {
    return false;
  }
  if (a.parent.kind != b.parent.kind) {
    return false;
  }
  if (a.parent.kind != ParentKind::None && a.parent.id != b.parent.id) {
    return false;
  }
  if (a.children != b.children || a.visible != b.visible || a.draw_index != b.draw_index ||
      a.z_index != b.z_index || a.z_relative != b.z_relative || a.behind != b.behind ||
      a.clip != b.clip || a.custom_rect != b.custom_rect ||
      a.visibility_layer != b.visibility_layer || a.texture_filter != b.texture_filter ||
      a.texture_repeat != b.texture_repeat || a.content_version != b.content_version ||
      a.has_material != b.has_material || a.use_parent_material != b.use_parent_material) {
    return false;
  }
  if (a.has_material && a.material != b.material) {
    return false;
  }
  if (!params_equal(a.instance_params, b.instance_params)) {
    return false;
  }
  return arrays_equal_bits(a.xform, b.xform) && arrays_equal_bits(a.modulate, b.modulate) &&
         arrays_equal_bits(a.self_modulate, b.self_modulate) &&
         arrays_equal_bits(a.custom_rect_rect, b.custom_rect_rect);
}

bool canvas_state_equal(const CanvasState &a, const CanvasState &b) {
  if (a.origin != b.origin || a.role != b.role || a.attached != b.attached || a.items != b.items) {
    return false;
  }
  // new at /6: layer/sublayer participate too (render-stream.md "Canvases and items"); every pre-/6
  // CanvasState leaves them at the default (0, 0), so this is a no-op for /2-/5 comparisons.
  if (a.layer != b.layer || a.sublayer != b.sublayer) {
    return false;
  }
  // new at /5: canvas modulate participates too (render-stream.md "Canvases and items"); every pre-/5
  // CanvasState leaves it at the default kWhite, so this is a no-op for /2-/4 comparisons.
  return arrays_equal_bits(a.xform, b.xform) && arrays_equal_bits(a.modulate, b.modulate);
}

bool canvas_texture_info_equal(const CanvasTextureInfo &a, const CanvasTextureInfo &b) {
  if (a.has_diffuse != b.has_diffuse) {
    return false;
  }
  if (a.has_diffuse && a.diffuse != b.diffuse) {
    return false;
  }
  return a.filter == b.filter && a.repeat == b.repeat && a.has_maps == b.has_maps &&
      a.normal == b.normal && a.specular == b.specular && arrays_equal_bits(a.shading, b.shading);
}

// render-stream.md "Transaction record": "Its `textures` lists exactly the entries
// that are new or differ in any JSON value." Textures carry no floats and no content_version
// exemption, so every field participates.
//
// HC3: a surface whose `hash` is a capture-local key (MeshSurface::hash_is_key) is a dynamic /11 one,
// whose bytes the content serial already compares (mesh_entry_equal): its key is not compared with
// a real hash, so a snapshot taken while a viewer below /11 read the hashes and one taken after
// compare exactly as two hashed ones would (equal serials mean equal bytes).
bool mesh_surface_equal(const MeshSurface &a, const MeshSurface &b) {
  return (a.hash_is_key != b.hash_is_key || a.hash == b.hash) &&
         a.payload_bytes == b.payload_bytes && a.primitive == b.primitive &&
         a.format == b.format && a.vertex_count == b.vertex_count && a.index_count == b.index_count;
}

// render-stream.md "Meshes": a mesh whose surfaces travel as bodies (`ok`, flagged, with at
// least one surface).
bool is_dynamic_mesh(const MeshEntry &m) {
  return m.dynamic && m.status == MeshStatus::Ok && !m.surfaces.empty();
}

bool same_mesh_shape(const MeshEntry &a, const MeshEntry &b) {
  if (a.surfaces.size() != b.surfaces.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.surfaces.size(); ++i) {
    const MeshSurface &x = a.surfaces[i];
    const MeshSurface &y = b.surfaces[i];
    if (x.primitive != y.primitive || x.format != y.format || x.vertex_count != y.vertex_count ||
        x.index_count != y.index_count) {
      return false;
    }
  }
  return true;
}

// render-stream.md "Meshes" (the serial rule): a /11 patch entry for a
// dynamic mesh sends its bodies (u8 non-null) unless the base's entry was already dynamic, with the
// same surface count and shape fields, and the same content serial. A function of (B, T) alone.
bool mesh_bodies_needed(const MeshEntry *base, const MeshEntry &cur) {
  if (!is_dynamic_mesh(cur)) {
    return false;  // static, unsupported or freed: u8 is null and nothing is held
  }
  if (base == nullptr || !is_dynamic_mesh(*base) || !same_mesh_shape(*base, cur)) {
    return true;  // new entry, the transition from static, or a shape change
  }
  return base->content_serial != cur.content_serial;
}

bool unsupported_equal(const std::vector<UnsupportedRef> &a, const std::vector<UnsupportedRef> &b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (a[i].op != b[i].op || a[i].has_item != b[i].has_item ||
        (a[i].has_item && a[i].item != b[i].item) || a[i].reason != b[i].reason) {
      return false;
    }
  }
  return true;
}

// render-stream.md "Meshes": "exactly the texture table's full/patch/resolve semantics",
// so every JSON field participates (no content_version-style exemption, same as textures).
//
// A changed dynamic mesh body puts the mesh in the patch.
bool mesh_entry_equal(const MeshEntry &a, const MeshEntry &b) {
  if (a.origin != b.origin || a.adopted_content != b.adopted_content) {
    return false;
  }
  if (is_dynamic_mesh(a) != is_dynamic_mesh(b) ||
      (is_dynamic_mesh(a) && a.content_serial != b.content_serial)) {
    return false;
  }
  if (a.status != b.status || a.has_reason != b.has_reason) {
    return false;
  }
  if (a.has_reason && a.reason != b.reason) {
    return false;
  }
  if (a.version != b.version || a.has_aabb != b.has_aabb) {
    return false;
  }
  if (a.has_aabb && !arrays_equal_bits(a.custom_aabb, b.custom_aabb)) {
    return false;
  }
  if (a.surfaces.size() != b.surfaces.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.surfaces.size(); ++i) {
    if (!mesh_surface_equal(a.surfaces[i], b.surfaces[i])) {
      return false;
    }
  }
  return true;
}

// PM1: a patch lists a multimesh entry that differs
// in any JSON value other than the two offsets -- its custom AABB floats included (by bit
// pattern), its buffer not (rule 3 decides that from the serials).
bool multimesh_entry_equal(const MultimeshEntry &a, const MultimeshEntry &b) {
  if (a.origin != b.origin || a.status != b.status || a.has_reason != b.has_reason ||
      (a.has_reason && a.reason != b.reason) || a.version != b.version ||
      a.has_mesh != b.has_mesh || (a.has_mesh && a.mesh != b.mesh) || a.format != b.format ||
      a.colors != b.colors || a.custom != b.custom || a.instances != b.instances ||
      a.visible != b.visible) {
    return false;
  }
  return a.status == MultimeshStatus::Freed || arrays_equal_bits(a.custom_aabb, b.custom_aabb);
}

// Rule 3: an `ok` entry writes its buffer in a full transaction (base null here too), for an
// entry new to the table, when the base entry was not `ok`, after a change of instances, format,
// colors or custom, and otherwise exactly when its buffer serial moved between base and target.
bool multimesh_buffer_needed(const MultimeshEntry *base, const MultimeshEntry &cur) {
  if (cur.status != MultimeshStatus::Ok) {
    return false;
  }
  if (base == nullptr || base->status != MultimeshStatus::Ok || base->instances != cur.instances ||
      base->format != cur.format || base->colors != cur.colors || base->custom != cur.custom) {
    return true;
  }
  return base->buffer_serial != cur.buffer_serial;
}

const char kAddMultimeshOp[] = "canvas_item_add_multimesh";

// a patch lists a viewport entry that is new or differs from the
// base's in any JSON value (`f` is derived, not stored) or any of its floats, by bit pattern.
bool viewport_entry_equal(const ViewportEntry &a, const ViewportEntry &b) {
  if (a.id != b.id || a.origin != b.origin || a.has_parent != b.has_parent ||
      (a.has_parent && a.parent != b.parent) || a.active != b.active ||
      a.active_seq != b.active_seq || a.size_w != b.size_w || a.size_h != b.size_h ||
      a.transparent != b.transparent || a.update != b.update || a.once_seq != b.once_seq ||
      a.clear != b.clear || a.clear_seq != b.clear_seq || a.disable_2d != b.disable_2d ||
      a.renders_3d != b.renders_3d || a.hdr_2d != b.hdr_2d || a.msaa_2d != b.msaa_2d ||
      a.canvas_cull_mask != b.canvas_cull_mask ||
      a.default_texture_filter != b.default_texture_filter ||
      a.default_texture_repeat != b.default_texture_repeat ||
      a.snap_2d_transforms != b.snap_2d_transforms || a.snap_2d_vertices != b.snap_2d_vertices ||
      a.canvases.size() != b.canvases.size() ||
      std::memcmp(a.global_xform.data(), b.global_xform.data(), sizeof(a.global_xform)) != 0) {
    return false;
  }
  for (std::size_t i = 0; i < a.canvases.size(); ++i) {
    const ViewportCanvasRow &x = a.canvases[i];
    const ViewportCanvasRow &y = b.canvases[i];
    if (x.canvas != y.canvas || x.layer != y.layer || x.sublayer != y.sublayer ||
        std::memcmp(x.xform.data(), y.xform.data(), sizeof(x.xform)) != 0) {
      return false;
    }
  }
  return true;
}

// PM5 (render-stream.md "Particles"): a patch lists an entry whose JSON fields or floats
// (by bit pattern) differ from the base's.
bool particles_entry_equal(const ParticlesEntry &a, const ParticlesEntry &b) {
  if (a.status != b.status || a.has_reason != b.has_reason ||
      (a.has_reason && a.reason != b.reason) || a.version != b.version ||
      a.mode_2d != b.mode_2d || a.emitting != b.emitting || a.amount != b.amount ||
      a.one_shot != b.one_shot || a.fixed_fps != b.fixed_fps || a.interpolate != b.interpolate ||
      a.fractional_delta != b.fractional_delta || a.local != b.local ||
      a.draw_order != b.draw_order || a.transform_align != b.transform_align ||
      a.trails != b.trails || a.trail_poses != b.trail_poses || a.seed != b.seed ||
      a.restarts != b.restarts || a.emits != b.emits ||
      a.process_requests != b.process_requests || a.process_material != b.process_material ||
      a.draw_passes != b.draw_passes || a.subemitter != b.subemitter) {
    return false;
  }
  if ((a.floats == nullptr) != (b.floats == nullptr)) {
    return false;
  }
  if (a.floats == nullptr || a.floats == b.floats) {
    return true;
  }
  return a.floats->size() == b.floats->size() &&
         (a.floats->empty() ||
          std::memcmp(a.floats->data(), b.floats->data(), a.floats->size() * sizeof(float)) == 0);
}

const char kAddParticlesOp[] = "canvas_item_add_particles";

// The emits of the chunks in (after, upto] of `tail`, in call order.
void append_emits(const std::shared_ptr<const EmitTail> &tail, std::uint64_t after,
                  std::uint64_t upto, std::vector<ParticleEmit> *out) {
  if (tail == nullptr) {
    return;
  }
  for (const std::shared_ptr<const EmitChunk> &chunk : *tail) {
    if (chunk != nullptr && chunk->frame > after && chunk->frame <= upto) {
      out->insert(out->end(), chunk->emits.begin(), chunk->emits.end());
    }
  }
}

// render-stream.md "Shaders and materials": exactly the texture/mesh table's full,
// patch and resolve semantics, so every JSON field participates.
bool default_texture_ref_equal(const DefaultTextureRef &a, const DefaultTextureRef &b) {
  return a.name == b.name && a.index == b.index && a.tex == b.tex;
}

bool builtin_cim_equal(const BuiltinCanvasItemMaterial &a, const BuiltinCanvasItemMaterial &b) {
  return a.blend_mode == b.blend_mode && a.light_mode == b.light_mode &&
         a.particles_animation == b.particles_animation;
}

bool shader_entry_equal(const ShaderEntry &a, const ShaderEntry &b) {
  if (a.origin != b.origin) {
    return false;
  }
  if (a.status != b.status || a.has_reason != b.has_reason) {
    return false;
  }
  if (a.has_reason && a.reason != b.reason) {
    return false;
  }
  if (a.version != b.version || a.has_mode != b.has_mode) {
    return false;
  }
  if (a.has_mode && a.mode != b.mode) {
    return false;
  }
  if (a.has_source != b.has_source) {
    return false;
  }
  if (a.has_source && a.source != b.source) {
    return false;
  }
  if (a.has_hash != b.has_hash) {
    return false;
  }
  if (a.has_hash && a.hash != b.hash) {
    return false;
  }
  if (a.payload_bytes != b.payload_bytes || a.has_builtin != b.has_builtin) {
    return false;
  }
  if (a.has_builtin && !builtin_cim_equal(a.builtin, b.builtin)) {
    return false;
  }
  if (a.has_ppm != b.has_ppm || (a.has_ppm && a.ppm != b.ppm)) {
    return false;  // PM5: the particle_process_material builtin
  }
  if (a.uses != b.uses) {
    return false;
  }
  if (a.default_textures.size() != b.default_textures.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.default_textures.size(); ++i) {
    if (!default_texture_ref_equal(a.default_textures[i], b.default_textures[i])) {
      return false;
    }
  }
  return true;
}

bool material_entry_equal(const MaterialEntry &a, const MaterialEntry &b) {
  if (a.origin != b.origin) {
    return false;
  }
  if (a.status != b.status || a.has_reason != b.has_reason) {
    return false;
  }
  if (a.has_reason && a.reason != b.reason) {
    return false;
  }
  if (a.version != b.version || a.has_shader != b.has_shader) {
    return false;
  }
  if (a.has_shader && a.shader != b.shader) {
    return false;
  }
  return params_equal(a.params, b.params);
}

bool texture_entry_equal(const TextureEntry &a, const TextureEntry &b) {
  // new at /8: origin, adopted_content and source_format participate in the entry's identity
  // (they are defaults below /8, so every earlier comparison is unchanged).
  if (a.origin != b.origin || a.adopted_content != b.adopted_content ||
      a.has_source_format != b.has_source_format ||
      (a.has_source_format && a.source_format != b.source_format)) {
    return false;
  }
  if (a.kind != b.kind || a.status != b.status || a.has_reason != b.has_reason) {
    return false;
  }
  if (a.has_reason && a.reason != b.reason) {
    return false;
  }
  if (a.version != b.version || a.has_hash != b.has_hash) {
    return false;
  }
  if (a.has_hash && a.hash != b.hash) {
    return false;
  }
  if (a.has_format != b.has_format) {
    return false;
  }
  if (a.has_format && a.format != b.format) {
    return false;
  }
  if (a.width != b.width || a.height != b.height || a.mipmaps != b.mipmaps ||
      a.pending_astc != b.pending_astc || a.pending_astc4096 != b.pending_astc4096 ||
      a.size_override_w != b.size_override_w || a.size_override_h != b.size_override_h ||
      a.payload_bytes != b.payload_bytes || a.has_canvas != b.has_canvas) {
    return false;
  }
  if (a.has_canvas && !canvas_texture_info_equal(a.canvas, b.canvas)) {
    return false;
  }
  // new at /16: the kind key (`viewport` or `target`; a freed entry keeps its last value).
  if (a.kind == TextureKind::Viewport && a.viewport != b.viewport) {
    return false;
  }
  if (a.kind == TextureKind::Proxy &&
      (a.has_target != b.has_target || (a.has_target && a.target != b.target))) {
    return false;
  }
  // new at /9: variants (empty below /9) take part in the entry's identity, so a variant that
  // appears at an equal version is a patch entry.
  if (a.variants.size() != b.variants.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.variants.size(); ++i) {
    const TextureVariant &x = a.variants[i];
    const TextureVariant &y = b.variants[i];
    if (x.encoding != y.encoding || x.hash != y.hash || x.payload_bytes != y.payload_bytes ||
        x.has_format != y.has_format || x.format != y.format || x.has_params != y.has_params ||
        x.params != y.params || x.opacity_hash != y.opacity_hash ||
        x.opacity_payload_bytes != y.opacity_payload_bytes) {
      return false;
    }
  }
  return true;
}

// canvas2d "Canvas 2D": `globals` lists new and changed entries (by their bits, so a NaN equals
// itself) and `removed_globals` the names that left, both by a merge of the two sorted tables.
void diff_globals(const std::shared_ptr<const std::vector<Param>> &base,
                  const std::shared_ptr<const std::vector<Param>> &cur, Transaction *t) {
  if (base == cur) {
    return;
  }
  static const std::vector<Param> kNone;
  const std::vector<Param> &b = base ? *base : kNone;
  const std::vector<Param> &c = cur ? *cur : kNone;
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < b.size() || j < c.size()) {
    if (j == c.size() || (i < b.size() && param_name_less(b[i].name, c[j].name))) {
      t->removed_globals.push_back(b[i++].name);
    } else if (i == b.size() || param_name_less(c[j].name, b[i].name)) {
      t->globals.push_back(c[j++]);
    } else {
      if (!param_equal(b[i], c[j])) {
        t->globals.push_back(c[j]);
      }
      ++i;
      ++j;
    }
  }
}

// The globals of the state that `txn` makes of `base` (null for a full).
std::shared_ptr<const std::vector<Param>> resolve_globals(
    const std::shared_ptr<const std::vector<Param>> &base, const Transaction &txn) {
  if (txn.globals.empty() && txn.removed_globals.empty()) {
    return base;
  }
  const auto less = [](const std::string &a, const std::string &b) { return param_name_less(a, b); };
  std::map<std::string, Param, decltype(less)> globals(less);
  if (base) {
    for (const Param &global : *base) {
      globals[global.name] = global;
    }
  }
  for (const std::string &name : txn.removed_globals) {
    globals.erase(name);
  }
  for (const Param &global : txn.globals) {
    globals[global.name] = global;
  }
  if (globals.empty()) {
    return nullptr;
  }
  auto out = std::make_shared<std::vector<Param>>();
  out->reserve(globals.size());
  for (auto &[name, global] : globals) {
    (void)name;
    out->push_back(std::move(global));
  }
  return out;
}

ItemEntry full_entry(const ItemState &item) {
  ItemEntry entry;
  entry.state = item;
  entry.commands_null = false;
  return entry;
}

}  // namespace

bool viewport_entries_equal(const ViewportEntry &a, const ViewportEntry &b) {
  return viewport_entry_equal(a, b);
}

bool skeleton_entries_equal(const SkeletonEntry &a, const SkeletonEntry &b) {
  return a.id == b.id && a.floats.size() == b.floats.size() &&
         (a.floats.empty() || std::memcmp(a.floats.data(), b.floats.data(), a.floats.size() * sizeof(float)) == 0);
}

bool light_entries_equal(const PointLightEntry &a, const PointLightEntry &b) {
  return a.id == b.id && a.canvas == b.canvas && a.order == b.order && a.blend == b.blend &&
         a.item_mask == b.item_mask && a.z == b.z && a.layers == b.layers && a.texture == b.texture &&
         arrays_equal_bits(a.floats, b.floats);
}

bool multimesh_entries_equal(const MultimeshEntry &a, const MultimeshEntry &b) {
  if (a.id != b.id || !multimesh_entry_equal(a, b) || multimesh_buffer_needed(&a, b)) {
    return false;
  }
  return a.buffer == b.buffer ||
         (a.buffer && b.buffer && a.buffer->size() == b.buffer->size() &&
          (a.buffer->empty() ||
           std::memcmp(a.buffer->data(), b.buffer->data(), a.buffer->size() * sizeof(float)) == 0));
}

Transaction make_full(const Snapshot &cur) {
  TxMeta meta;
  meta.version = cur.version;
  meta.seq = cur.seq;
  meta.frame = cur.frame;
  return make_full(cur, meta);
}

Transaction make_full(const Snapshot &cur, const TxMeta &meta) {
  Transaction t;
  t.version = meta.version;
  t.seq = meta.seq;
  t.frame = meta.frame;
  t.t_us = meta.t_us;
  t.encoding = Encoding::Full;
  t.base_seq.reset();
  t.failures = cur.failures;
  t.unsupported = cur.unsupported;
  t.unknown_items = cur.unknown_items;
  t.shader_time = cur.shader_time;  // P3-TM: complete, never patched
  t.root_view = cur.root_view;      // canvas2d: complete, never patched
  if (cur.globals) {
    t.globals = *cur.globals;
  }
  t.default_texture_filter = cur.default_texture_filter;
  t.default_texture_repeat = cur.default_texture_repeat;
  t.canvases = cur.canvases.vector();
  t.textures = cur.textures.vector();
  t.meshes = cur.meshes.vector();  // A full sends every dynamic body.
  t.shaders = cur.shaders.vector();
  t.materials = cur.materials.vector();
  // PM1 rules 1 and 3: every entry, every `ok` buffer (multimesh_buffers_held stays empty).
  t.multimeshes = cur.multimeshes;
  t.perturb_instance = meta.perturb_instance;
  // PM5: every entry; the emits of T's own frame only (a joiner does not replay history).
  t.particles = cur.particles;
  append_emits(cur.emit_tail, cur.frame - 1, cur.frame, &t.particle_emits);
  t.perturb_seed = meta.perturb_seed;
  t.skeletons = cur.skeletons;
  t.lights = cur.lights;
  t.viewports = cur.viewports;  // a full lists every entry, no removed
  t.items.reserve(cur.items.size());
  for (const ItemState &item : cur.items) {
    t.items.push_back(full_entry(item));
  }
  return t;
}

namespace {

// The capture's resource vectors are normally already strictly ordered by id. Use that
// storage directly; for other callers preserve the last-entry-wins rule for repeated ids.
template <typename T>
class IdIndex {
 public:
  explicit IdIndex(const std::vector<T> &table) : table_(table) {
    if (std::adjacent_find(table.begin(), table.end(),
                           [](const T &a, const T &b) { return a.id >= b.id; }) == table.end()) {
      return;
    }
    entries_.reserve(table.size());
    for (const T &entry : table) {
      entries_.push_back(&entry);
    }
    std::stable_sort(entries_.begin(), entries_.end(),
                     [](const T *a, const T *b) { return a->id < b->id; });
    std::size_t out = 0;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
      if (i + 1 < entries_.size() && entries_[i + 1]->id == entries_[i]->id) {
        continue;
      }
      entries_[out++] = entries_[i];
    }
    entries_.resize(out);
  }

  const T *find(std::uint32_t id) const {
    if (entries_.empty()) {
      const auto it = std::lower_bound(table_.begin(), table_.end(), id,
                                      [](const T &e, std::uint32_t key) { return e.id < key; });
      return it != table_.end() && it->id == id ? &*it : nullptr;
    }
    const auto it = std::lower_bound(entries_.begin(), entries_.end(), id,
                                     [](const T *e, std::uint32_t key) { return e->id < key; });
    return it != entries_.end() && (*it)->id == id ? *it : nullptr;
  }

  // Both indexes are sorted and unique. Merge their IDs to emit removals in ascending order.
  void removed_from(const IdIndex &other, std::vector<std::uint32_t> *out) const {
    std::size_t j = 0;
    for (std::size_t i = 0; i < size(); ++i) {
      const std::uint32_t id = at(i).id;
      while (j < other.size() && other.at(j).id < id) {
        ++j;
      }
      if (j == other.size() || other.at(j).id != id) {
        out->push_back(id);
      }
    }
  }

 private:
  std::size_t size() const { return entries_.empty() ? table_.size() : entries_.size(); }
  const T &at(std::size_t i) const { return entries_.empty() ? table_[i] : *entries_[i]; }

  const std::vector<T> &table_;
  std::vector<const T *> entries_;
};

// walks two tables chunk by chunk, ascending by id.
// `removed(id)` gets every id of `base` that `cur` does not hold, `changed(entry, prev)` every
// entry of `cur` that is not the very entry `base` holds (prev: base's entry of that id, or null).
// A chunk both tables share is skipped whole, an entry both share is skipped.
template <typename T, typename Removed, typename Changed>
void diff_tables(const SharedTable<T> &base, const SharedTable<T> &cur, Removed removed,
                 Changed changed) {
  const auto &bc = base.chunks();
  const auto &cc = cur.chunks();
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < bc.size() || j < cc.size()) {
    if (j == cc.size() || (i < bc.size() && bc[i]->key < cc[j]->key)) {
      for (const auto &p : bc[i]->entries) {
        removed(p->id);
      }
      ++i;
      continue;
    }
    if (i == bc.size() || cc[j]->key < bc[i]->key) {
      for (const auto &p : cc[j]->entries) {
        changed(*p, static_cast<const T *>(nullptr));
      }
      ++j;
      continue;
    }
    if (bc[i] != cc[j]) {
      const auto &be = bc[i]->entries;
      const auto &ce = cc[j]->entries;
      std::size_t a = 0;
      std::size_t b = 0;
      while (a < be.size() || b < ce.size()) {
        if (b == ce.size() || (a < be.size() && be[a]->id < ce[b]->id)) {
          removed(be[a]->id);
          ++a;
        } else if (a == be.size() || ce[b]->id < be[a]->id) {
          changed(*ce[b], static_cast<const T *>(nullptr));
          ++b;
        } else {
          if (be[a] != ce[b]) {
            changed(*ce[b], be[a].get());
          }
          ++a;
          ++b;
        }
      }
    }
    ++i;
    ++j;
  }
}

}  // namespace

Transaction make_patch(const Snapshot &base, const Snapshot &cur) {
  TxMeta meta;
  meta.version = cur.version;
  meta.seq = cur.seq;
  meta.frame = cur.frame;
  meta.base_seq = base.seq;
  return make_patch(base, cur, meta);
}

static Transaction make_patch_impl(const Snapshot &base, const Snapshot &cur, const TxMeta &meta,
                                   std::vector<BorrowedItemEntry> *borrowed_items) {
  Transaction t;
  t.version = meta.version;
  t.seq = meta.seq;
  t.frame = meta.frame;
  t.t_us = meta.t_us;
  t.encoding = Encoding::Patch;
  t.base_seq = meta.base_seq;
  t.failures = cur.failures;
  t.unsupported = cur.unsupported;
  t.unknown_items = cur.unknown_items;
  t.shader_time = cur.shader_time;  // P3-TM: complete, never patched
  t.root_view = cur.root_view;      // canvas2d: complete, never patched
  t.default_texture_filter = cur.default_texture_filter;
  t.default_texture_repeat = cur.default_texture_repeat;
  diff_globals(base.globals, cur.globals, &t);

  // P3-CAP: sorted id indexes (one allocation per table) instead of node-based maps and sets.

  // HC4a: canvases and items by their shared chunks (diff_tables): a chunk or an entry `cur`
  // shares with `base` is equal without a comparison.
  diff_tables(
      base.canvases, cur.canvases, [&t](std::uint32_t id) { t.removed_canvases.push_back(id); },
      [&t](const CanvasState &canvas, const CanvasState *prev) {
        if (prev == nullptr || !canvas_state_equal(*prev, canvas)) {
          t.canvases.push_back(canvas);
        }
      });
  // A patch inherits the base unsupported list when the lists match.
  t.unsupported_as_base = unsupported_equal(base.unsupported, cur.unsupported);

  diff_tables(
      base.items, cur.items, [&t](std::uint32_t id) { t.removed_items.push_back(id); },
      [&t, borrowed_items](const ItemState &item, const ItemState *prev) {
        const bool exists_in_base = prev != nullptr;
        if (exists_in_base && item_state_equal(*prev, item)) {
          return;
        }
        const bool commands_null = exists_in_base && prev->content_version == item.content_version;
        if (borrowed_items != nullptr) {
          borrowed_items->push_back({&item, commands_null});
        } else {
          ItemEntry &entry = t.items.emplace_back(item, commands_null);
          if (commands_null) {
            entry.state.commands.clear();  // not encoded; keeping it empty avoids ambiguity
          }
        }
      });

  // the resource tables by their shared chunks too; diff_tables
  // walks ascending by id, so removed_* and mesh_bodies_held are ascending.
  diff_tables(
      base.textures, cur.textures, [&t](std::uint32_t id) { t.removed_textures.push_back(id); },
      [&t](const TextureEntry &tex, const TextureEntry *prev) {
        if (prev == nullptr || !texture_entry_equal(*prev, tex)) {
          t.textures.push_back(tex);
        }
      });

  diff_tables(
      base.meshes, cur.meshes, [&t](std::uint32_t id) { t.removed_meshes.push_back(id); },
      [&t](const MeshEntry &mesh, const MeshEntry *prev) {
        if (prev != nullptr && mesh_entry_equal(*prev, mesh)) {
          return;
        }
        if (is_dynamic_mesh(mesh) && !mesh_bodies_needed(prev, mesh)) {
          t.mesh_bodies_held.push_back(mesh.id);
        }
        t.meshes.push_back(mesh);
      });

  diff_tables(
      base.shaders, cur.shaders, [&t](std::uint32_t id) { t.removed_shaders.push_back(id); },
      [&t](const ShaderEntry &shader, const ShaderEntry *prev) {
        if (prev == nullptr || !shader_entry_equal(*prev, shader)) {
          t.shaders.push_back(shader);
        }
      });
  diff_tables(
      base.materials, cur.materials,
      [&t](std::uint32_t id) { t.removed_materials.push_back(id); },
      [&t](const MaterialEntry &material, const MaterialEntry *prev) {
        if (prev == nullptr || !material_entry_equal(*prev, material)) {
          t.materials.push_back(material);
        }
      });

  t.perturb_instance = meta.perturb_instance;
  if (!cur.multimeshes.empty() || !base.multimeshes.empty()) {
    // PM1 rules 3 and 9: the entries that are new or differ, or whose buffer the target writes;
    // removed_multimeshes the base ids the target no longer names.
    const IdIndex<MultimeshEntry> base_mms(base.multimeshes);
    const IdIndex<MultimeshEntry> cur_mms(cur.multimeshes);
    base_mms.removed_from(cur_mms, &t.removed_multimeshes);
    for (const MultimeshEntry &mm : cur.multimeshes) {
      const MultimeshEntry *prev = base_mms.find(mm.id);
      const bool buffer = multimesh_buffer_needed(prev, mm);
      if (prev != nullptr && !buffer && multimesh_entry_equal(*prev, mm)) {
        continue;
      }
      if (mm.status == MultimeshStatus::Ok && !buffer) {
        t.multimesh_buffers_held.push_back(mm.id);  // cur.multimeshes is ascending, so this is too
      }
      t.multimeshes.push_back(mm);
    }
  }

  // PM5 ("The emit list"): the entries new or differing
  // since the base, the base ids the target no longer names, and the emits made in host frames
  // (B, T] that the target's tail still holds.
  t.perturb_seed = meta.perturb_seed;
  if (!cur.particles.empty() || !base.particles.empty()) {
    const IdIndex<ParticlesEntry> base_pts(base.particles);
    const IdIndex<ParticlesEntry> cur_pts(cur.particles);
    base_pts.removed_from(cur_pts, &t.removed_particles);
    for (const ParticlesEntry &p : cur.particles) {
      const ParticlesEntry *prev = base_pts.find(p.id);
      if (prev != nullptr && particles_entry_equal(*prev, p)) {
        continue;
      }
      t.particles.push_back(p);
    }
  }
  append_emits(cur.emit_tail, base.frame, cur.frame, &t.particle_emits);

  if (!cur.skeletons.empty() || !base.skeletons.empty()) {
    const IdIndex<SkeletonEntry> before(base.skeletons);
    before.removed_from(IdIndex<SkeletonEntry>(cur.skeletons), &t.removed_skeletons);
    for (const auto &s : cur.skeletons) {
      const auto *prev = before.find(s.id);
      if (!prev || prev->floats.size() != s.floats.size() ||
          std::memcmp(prev->floats.data(), s.floats.data(), s.floats.size() * sizeof(float)))
        t.skeletons.push_back(s);
    }
  }

  if (!cur.lights.empty() || !base.lights.empty()) {
    const IdIndex<PointLightEntry> before(base.lights);
    before.removed_from(IdIndex<PointLightEntry>(cur.lights), &t.removed_lights);
    for (const auto &light : cur.lights) {
      const auto *prev = before.find(light.id);
      if (!prev || prev->canvas != light.canvas || prev->order != light.order ||
          prev->blend != light.blend || prev->item_mask != light.item_mask ||
          prev->z != light.z || prev->layers != light.layers || prev->texture != light.texture ||
          std::memcmp(prev->floats.data(), light.floats.data(), sizeof(light.floats)) != 0) {
        t.lights.push_back(light);
      }
    }
  }

  if (!cur.viewports.empty() || !base.viewports.empty()) {
    // the entries new or differing since the base, and the base ids
    // the target no longer names.
    const IdIndex<ViewportEntry> base_vps(base.viewports);
    const IdIndex<ViewportEntry> cur_vps(cur.viewports);
    base_vps.removed_from(cur_vps, &t.removed_viewports);
    for (const ViewportEntry &v : cur.viewports) {
      const ViewportEntry *prev = base_vps.find(v.id);
      if (prev != nullptr && viewport_entry_equal(*prev, v)) {
        continue;
      }
      t.viewports.push_back(v);
    }
  }

  return t;
}

Transaction make_patch(const Snapshot &base, const Snapshot &cur, const TxMeta &meta) {
  return make_patch_impl(base, cur, meta, nullptr);
}

TransactionForEncoding make_patch_for_encoding(const Snapshot &base, const Snapshot &cur,
                                               const TxMeta &meta) {
  TransactionForEncoding out;
  out.transaction = make_patch_impl(base, cur, meta, &out.borrowed_items);
  return out;
}

Snapshot resolve(const Snapshot &base, const Transaction &txn) {
  Snapshot out;
  out.version = txn.version;
  out.seq = txn.seq;
  out.frame = txn.frame;
  out.failures = txn.failures;
  out.unsupported = txn.unsupported;
  out.unknown_items = txn.unknown_items;
  out.shader_time = txn.shader_time;
  out.root_view = txn.root_view;
  out.globals = resolve_globals(txn.encoding == Encoding::Full ? nullptr : base.globals, txn);
  out.default_texture_filter = txn.default_texture_filter;
  out.default_texture_repeat = txn.default_texture_repeat;

  if (txn.encoding == Encoding::Full) {
    out.canvases = txn.canvases;
    out.textures = txn.textures;
    out.meshes = txn.meshes;
    out.shaders = txn.shaders;
    out.materials = txn.materials;
    out.multimeshes = txn.multimeshes;
    out.particles = txn.particles;
    out.skeletons = txn.skeletons;
    out.lights = txn.lights;
    out.viewports = txn.viewports;
    out.items.reserve(txn.items.size());
    for (const ItemEntry &entry : txn.items) {
      out.items.push_back(entry.state);
    }
    return out;
  }

  std::map<std::uint32_t, CanvasState> canvases;
  for (const CanvasState &c : base.canvases) {
    canvases[c.id] = c;
  }
  for (std::uint32_t id : txn.removed_canvases) {
    canvases.erase(id);
  }
  for (const CanvasState &c : txn.canvases) {
    canvases[c.id] = c;
  }

  std::map<std::uint32_t, ItemState> items;
  for (const ItemState &i : base.items) {
    items[i.id] = i;
  }
  for (std::uint32_t id : txn.removed_items) {
    items.erase(id);
  }
  for (const ItemEntry &entry : txn.items) {
    ItemState state = entry.state;
    if (entry.commands_null) {
      auto base_it = items.find(state.id);
      if (base_it != items.end()) {
        state.commands = base_it->second.commands;
      }
    }
    items[state.id] = std::move(state);
  }

  std::map<std::uint32_t, TextureEntry> textures;
  for (const TextureEntry &tex : base.textures) {
    textures[tex.id] = tex;
  }
  for (std::uint32_t id : txn.removed_textures) {
    textures.erase(id);
  }
  for (const TextureEntry &tex : txn.textures) {
    textures[tex.id] = tex;
  }

  std::map<std::uint32_t, MeshEntry> meshes;
  for (const MeshEntry &mesh : base.meshes) {
    meshes[mesh.id] = mesh;
  }
  for (std::uint32_t id : txn.removed_meshes) {
    meshes.erase(id);
  }
  for (const MeshEntry &mesh : txn.meshes) {
    meshes[mesh.id] = mesh;
  }

  std::map<std::uint32_t, ShaderEntry> shaders;
  std::map<std::uint32_t, MaterialEntry> materials;
  for (const ShaderEntry &shader : base.shaders) {
    shaders[shader.id] = shader;
  }
  for (std::uint32_t id : txn.removed_shaders) {
    shaders.erase(id);
  }
  for (const ShaderEntry &shader : txn.shaders) {
    shaders[shader.id] = shader;
  }
  for (const MaterialEntry &material : base.materials) {
    materials[material.id] = material;
  }
  for (std::uint32_t id : txn.removed_materials) {
    materials.erase(id);
  }
  for (const MaterialEntry &material : txn.materials) {
    materials[material.id] = material;
  }

  out.canvases.reserve(canvases.size());
  for (auto &[id, c] : canvases) {
    (void)id;
    out.canvases.push_back(c);
  }
  out.items.reserve(items.size());
  for (auto &[id, i] : items) {
    (void)id;
    out.items.push_back(i);
  }
  out.textures.reserve(textures.size());
  for (auto &[id, tex] : textures) {
    (void)id;
    out.textures.push_back(tex);
  }
  out.meshes.reserve(meshes.size());
  for (auto &[id, mesh] : meshes) {
    (void)id;
    out.meshes.push_back(mesh);
  }
  out.shaders.reserve(shaders.size());
  for (auto &[id, shader] : shaders) {
    (void)id;
    out.shaders.push_back(shader);
  }
  out.materials.reserve(materials.size());
  for (auto &[id, material] : materials) {
    (void)id;
    out.materials.push_back(material);
  }
  // PM5: as the multimesh table (a listed entry always carries its floats).
  std::map<std::uint32_t, ParticlesEntry> pts;
  for (const ParticlesEntry &p : base.particles) {
    pts[p.id] = p;
  }
  for (std::uint32_t id : txn.removed_particles) {
    pts.erase(id);
  }
  for (const ParticlesEntry &p : txn.particles) {
    pts[p.id] = p;
  }
  out.particles.reserve(pts.size());
  for (auto &[id, p] : pts) {
    (void)id;
    out.particles.push_back(p);
  }
  // base minus the removed ids, each listed entry replacing or
  // inserting.
  std::map<std::uint32_t, ViewportEntry> vps;
  std::map<std::uint32_t, SkeletonEntry> skeletons;
  for (const auto &s : base.skeletons) skeletons[s.id] = s;
  for (auto id : txn.removed_skeletons) skeletons.erase(id);
  for (const auto &s : txn.skeletons) skeletons[s.id] = s;
  for (auto &[id, s] : skeletons) out.skeletons.push_back(std::move(s));
  std::map<std::uint32_t, PointLightEntry> lights;
  for (const auto &light : base.lights) lights[light.id] = light;
  for (auto id : txn.removed_lights) lights.erase(id);
  for (const auto &light : txn.lights) lights[light.id] = light;
  for (auto &[id, light] : lights) out.lights.push_back(std::move(light));
  for (const ViewportEntry &v : base.viewports) {
    vps[v.id] = v;
  }
  for (std::uint32_t id : txn.removed_viewports) {
    vps.erase(id);
  }
  for (const ViewportEntry &v : txn.viewports) {
    vps[v.id] = v;
  }
  out.viewports.reserve(vps.size());
  for (auto &[id, v] : vps) {
    (void)id;
    out.viewports.push_back(v);
  }
  // PM1: as the mesh table; an entry whose buffer_f is null keeps the floats the base held,
  // which a capture's entry already carries (its buffer pointer is the target's own).
  std::map<std::uint32_t, MultimeshEntry> mms;
  for (const MultimeshEntry &mm : base.multimeshes) {
    mms[mm.id] = mm;
  }
  for (std::uint32_t id : txn.removed_multimeshes) {
    mms.erase(id);
  }
  for (const MultimeshEntry &mm : txn.multimeshes) {
    mms[mm.id] = mm;
  }
  out.multimeshes.reserve(mms.size());
  for (auto &[id, mm] : mms) {
    (void)id;
    out.multimeshes.push_back(mm);
  }
  return out;
}

namespace {

template <typename T>
bool float_vectors_equal_bits(const std::vector<T> &a, const std::vector<T> &b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (!arrays_equal_bits(a[i], b[i])) {
      return false;
    }
  }
  return true;
}

bool command_equal_bits(const Command &a, const Command &b) {
  return a.kind == b.kind && a.antialiased == b.antialiased && a.has_tex == b.has_tex &&
         a.tex == b.tex && a.tile == b.tile && a.transpose == b.transpose &&
         a.clip_uv == b.clip_uv && arrays_equal_bits(a.rect, b.rect) &&
         arrays_equal_bits(a.src, b.src) && arrays_equal_bits(a.color, b.color) &&
         arrays_equal_bits(a.modulate, b.modulate) && a.name == b.name &&
         a.unsupported_reason == b.unsupported_reason && a.msdf_outline == b.msdf_outline &&
         floats_equal_bits(a.msdf_px_range, b.msdf_px_range) &&
         floats_equal_bits(a.msdf_scale, b.msdf_scale) &&
         arrays_equal_bits(a.line_from, b.line_from) && arrays_equal_bits(a.line_to, b.line_to) &&
         floats_equal_bits(a.width, b.width) && float_vectors_equal_bits(a.points, b.points) &&
         float_vectors_equal_bits(a.colors, b.colors) && float_vectors_equal_bits(a.uvs, b.uvs) &&
         a.indices == b.indices && a.triangle_count == b.triangle_count &&
         arrays_equal_bits(a.circle_position, b.circle_position) &&
         floats_equal_bits(a.circle_radius, b.circle_radius) &&
         arrays_equal_bits(a.np_margin_tl, b.np_margin_tl) &&
         arrays_equal_bits(a.np_margin_br, b.np_margin_br) && a.x_axis == b.x_axis &&
         a.y_axis == b.y_axis && a.draw_center == b.draw_center && a.mesh == b.mesh &&
         arrays_equal_bits(a.transform, b.transform) && a.clip_ignore == b.clip_ignore &&
         a.multimesh == b.multimesh && a.particles == b.particles;
}

}  // namespace

// Tripwire: a field added to Command must join command_equal_bits above (a field left out could
// keep a stale /11 digest and command list). Update the size here once it does.
#if defined(__x86_64__) && defined(__GLIBCXX__)
static_assert(sizeof(Command) == 328, "Command changed: update command_equal_bits, then this size");
#elif defined(_LIBCPP_VERSION) && ((defined(__x86_64__) && defined(_WIN32)) || defined(__APPLE__))
static_assert(sizeof(Command) == 320, "Command changed: update command_equal_bits, then this size");
#endif

bool command_lists_equal_bits(const std::vector<Command> &a, const std::vector<Command> &b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (!command_equal_bits(a[i], b[i])) {
      return false;
    }
  }
  return true;
}

namespace {

template <typename A>
bool bits_equal(const A &a, const A &b) {
  return std::memcmp(a.data(), b.data(), sizeof(typename A::value_type) * a.size()) == 0;
}

bool float_bits_equal(float a, float b) { return std::memcmp(&a, &b, sizeof(float)) == 0; }

bool param_identical(const Param &a, const Param &b) {
  return a.name == b.name && a.type == b.type && a.n == b.n && a.has_tex == b.has_tex &&
         a.tex == b.tex && double_vectors_equal_bits(a.floats, b.floats);
}

}  // namespace

// Tripwire: a field added to ItemState or CanvasState must join the difference functions below
// (a field left out would let the shadow oracle, and the mirror's republish test, miss it).
#if defined(__x86_64__) && defined(__GLIBCXX__)
static_assert(sizeof(ItemState) == 248, "ItemState changed: update item_state_difference, then this size");
static_assert(sizeof(CanvasState) == 80, "CanvasState changed: update canvas_state_difference, then this size");
#elif defined(_LIBCPP_VERSION) && ((defined(__x86_64__) && defined(_WIN32)) || defined(__APPLE__))
static_assert(sizeof(ItemState) == 248, "ItemState changed: update item_state_difference, then this size");
static_assert(sizeof(CanvasState) == 80, "CanvasState changed: update canvas_state_difference, then this size");
#endif

// HC4b: the resource entries' difference functions below compare every field; a field added to
// one of these structs must be added there too.
#if defined(__x86_64__) && defined(__GLIBCXX__)
static_assert(sizeof(TextureEntry) == 240, "TextureEntry changed: update texture_entry_difference");
static_assert(sizeof(TextureVariant) == 168, "TextureVariant changed: update texture_entry_difference");
static_assert(sizeof(MeshEntry) == 96, "MeshEntry changed: update mesh_entry_difference");
static_assert(sizeof(MeshSurface) == 88, "MeshSurface changed: update mesh_entry_difference");
static_assert(sizeof(ShaderEntry) == 144, "ShaderEntry changed: update shader_entry_difference");
static_assert(sizeof(MaterialEntry) == 40, "MaterialEntry changed: update material_entry_difference");
#elif defined(_LIBCPP_VERSION) && ((defined(__x86_64__) && defined(_WIN32)) || defined(__APPLE__))
static_assert(sizeof(TextureEntry) == 216, "TextureEntry changed: update texture_entry_difference");
static_assert(sizeof(TextureVariant) == 136, "TextureVariant changed: update texture_entry_difference");
static_assert(sizeof(MeshEntry) == 96, "MeshEntry changed: update mesh_entry_difference");
static_assert(sizeof(MeshSurface) == 80, "MeshSurface changed: update mesh_entry_difference");
static_assert(sizeof(ShaderEntry) == 136, "ShaderEntry changed: update shader_entry_difference");
static_assert(sizeof(MaterialEntry) == 40, "MaterialEntry changed: update material_entry_difference");
#endif

const char *texture_entry_difference(const TextureEntry &a, const TextureEntry &b) {
  if (a.id != b.id) {
    return "id";
  }
  // texture_entry_equal compares every other field (kind, status, reason, version, hash, format,
  // source_format, shape, size_override, payload_bytes, variants, both pending flags, canvas, origin,
  // adopted_content, and /16's viewport / target).
  return texture_entry_equal(a, b) ? nullptr : "entry";
}

const char *mesh_entry_difference(const MeshEntry &a, const MeshEntry &b) {
  if (a.id != b.id) {
    return "id";
  }
  if (a.dynamic != b.dynamic || a.content_serial != b.content_serial) {
    return "dynamic";
  }
  if (!mesh_entry_equal(a, b)) {
    return "entry";
  }
  for (std::size_t i = 0; i < a.surfaces.size(); ++i) {
    const MeshSurface &x = a.surfaces[i];
    const MeshSurface &y = b.surfaces[i];
    if (x.hash_is_key != y.hash_is_key || x.hash != y.hash) {
      return "surface hash";
    }
    if ((x.body == nullptr) != (y.body == nullptr) ||
        (x.body != nullptr && x.body != y.body && *x.body != *y.body)) {
      return "surface body";
    }
  }
  return nullptr;
}

const char *shader_entry_difference(const ShaderEntry &a, const ShaderEntry &b) {
  if (a.id != b.id) {
    return "id";
  }
  if (!shader_entry_equal(a, b)) {
    return "entry";
  }
  return nullptr;
}

const char *material_entry_difference(const MaterialEntry &a, const MaterialEntry &b) {
  if (a.id != b.id) {
    return "id";
  }
  if (!material_entry_equal(a, b)) {
    return "entry";
  }
  return nullptr;
}

const char *item_state_difference(const ItemState &a, const ItemState &b) {
  if (a.id != b.id) return "id";
  if (a.origin != b.origin) return "origin";
  if (a.parent.kind != b.parent.kind || a.parent.id != b.parent.id) return "parent";
  if (a.children != b.children) return "children";
  if (!bits_equal(a.xform, b.xform)) return "xform";
  if (!bits_equal(a.modulate, b.modulate)) return "modulate";
  if (!bits_equal(a.self_modulate, b.self_modulate)) return "self_modulate";
  if (a.visible != b.visible) return "visible";
  if (a.draw_index != b.draw_index) return "draw_index";
  if (a.z_index != b.z_index) return "z_index";
  if (a.z_relative != b.z_relative) return "z_relative";
  if (a.behind != b.behind) return "behind";
  if (a.clip != b.clip) return "clip";
  if (a.custom_rect != b.custom_rect) return "custom_rect";
  if (!bits_equal(a.custom_rect_rect, b.custom_rect_rect)) return "custom_rect_rect";
  if (a.visibility_layer != b.visibility_layer) return "visibility_layer";
  if (a.texture_filter != b.texture_filter) return "texture_filter";
  if (a.texture_repeat != b.texture_repeat) return "texture_repeat";
  if (a.content_version != b.content_version) return "content_version";
  if (!a.commands.shares(b.commands) &&
      !command_lists_equal_bits(a.commands.vector(), b.commands.vector())) {
    return "commands";
  }
  if (a.has_material != b.has_material || a.material != b.material) return "material";
  if (a.use_parent_material != b.use_parent_material) return "use_parent_material";
  if (a.instance_params.size() != b.instance_params.size()) return "instance_params";
  for (std::size_t i = 0; i < a.instance_params.size(); ++i) {
    if (!param_identical(a.instance_params[i], b.instance_params[i])) return "instance_params";
  }
  const CanvasGroupState &ga = a.canvas_group;
  const CanvasGroupState &gb = b.canvas_group;
  if (ga.mode != gb.mode || !float_bits_equal(ga.clear_margin, gb.clear_margin) ||
      ga.fit_empty != gb.fit_empty || !float_bits_equal(ga.fit_margin, gb.fit_margin) ||
      ga.blur_mipmaps != gb.blur_mipmaps) {
    return "canvas_group";
  }
  if (a.copy_to_backbuffer != b.copy_to_backbuffer ||
      !bits_equal(a.copy_to_backbuffer_rect, b.copy_to_backbuffer_rect)) {
    return "copy_to_backbuffer";
  }
  if (a.skeleton != b.skeleton) return "skeleton";
  if (a.light_mask != b.light_mask) return "light_mask";
  if (a.use_identity_transform != b.use_identity_transform) return "use_identity_transform";
  return nullptr;
}

const char *canvas_state_difference(const CanvasState &a, const CanvasState &b) {
  if (a.id != b.id) return "id";
  if (a.origin != b.origin) return "origin";
  if (a.role != b.role) return "role";
  if (a.attached != b.attached) return "attached";
  if (a.layer != b.layer || a.sublayer != b.sublayer) return "layer";
  if (!bits_equal(a.xform, b.xform)) return "xform";
  if (a.items != b.items) return "items";
  if (!bits_equal(a.modulate, b.modulate)) return "modulate";
  return nullptr;
}

namespace {

void insert_sorted(std::vector<std::string> *list, const char *name) {
  if (std::find(list->begin(), list->end(), name) == list->end()) {
    list->insert(std::lower_bound(list->begin(), list->end(), std::string(name)), name);
  }
}

void erase_name(std::vector<std::string> *list, const char *name) {
  const auto it = std::find(list->begin(), list->end(), name);
  if (it != list->end()) {
    list->erase(it);
  }
}

}  // namespace

void observe_multimesh_features(Features *features) {
  insert_sorted(&features->ops, "add_multimesh");
  insert_sorted(&features->resources, "multimesh");
  erase_name(&features->observed_unsupported_ops, kAddMultimeshOp);
}

void observe_particles_features(Features *features) {
  insert_sorted(&features->ops, "add_particles");
  insert_sorted(&features->resources, "particles");
  erase_name(&features->observed_unsupported_ops, kAddParticlesOp);
}

namespace {

// Only variant bodies are optional. Opacity proofs follow the ordinary inline limit.
std::vector<PayloadName> collect_names(const Snapshot &state, bool variants) {
  std::vector<PayloadName> out;
  std::set<std::string> seen;
  const auto add = [&](const std::string &hash, std::uint64_t bytes) {
    if (!hash.empty() && seen.insert(hash).second) {
      out.push_back(PayloadName{hash, bytes});
    }
  };
  for (const TextureEntry &t : state.textures) {
    if (t.kind != TextureKind::Image || t.status != TextureStatus::Ok) {
      continue;
    }
    if (t.has_hash) {
      add(t.hash, t.payload_bytes);
    }
    for (const TextureVariant &variant : t.variants) {
      if (variants) {
        add(variant.hash, variant.payload_bytes);
      }
      add(variant.opacity_hash, variant.opacity_payload_bytes);
    }
  }
  for (const MeshEntry &m : state.meshes) {
    if (m.status != MeshStatus::Ok || is_dynamic_mesh(m)) {
      continue;  // a dynamic surface has no hash and is not in names(S)
    }
    for (const MeshSurface &surface : m.surfaces) {
      add(surface.hash, surface.payload_bytes);
    }
  }
  for (const ShaderEntry &sh : state.shaders) {
    if (sh.status == ShaderStatus::Ok && sh.has_source && sh.source == ShaderSource::Payload &&
        sh.has_hash) {
      add(sh.hash, sh.payload_bytes);
    }
  }
  return out;
}

}  // namespace

std::vector<PayloadName> payload_names(const Snapshot &state) {
  return collect_names(state, true);
}

std::vector<PayloadName> inline_names(const Snapshot &state, const InlinePolicy &policy) {
  std::vector<PayloadName> out = collect_names(state, policy.inline_variants);
  out.erase(std::remove_if(out.begin(), out.end(),
                           [&](const PayloadName &n) {
                             return n.payload_bytes > policy.inline_max_bytes;
                           }),
            out.end());
  return out;
}

std::vector<PayloadName> records_before(const Snapshot *base, const Snapshot &target,
                                        const InlinePolicy &policy) {
  std::vector<PayloadName> out = inline_names(target, policy);
  if (base == nullptr) {
    return out;
  }
  std::set<std::string> held;
  for (PayloadName &name : inline_names(*base, policy)) {
    held.insert(std::move(name.hash));
  }
  out.erase(std::remove_if(out.begin(), out.end(),
                           [&](const PayloadName &n) { return held.count(n.hash) != 0; }),
            out.end());
  return out;
}

std::vector<PayloadName> RecordPlanner::next(const Snapshot *base, const Snapshot &target) {
  if (!lifelong_) {
    return records_before(base, target, policy_);
  }
  std::vector<PayloadName> out;
  for (PayloadName &name : inline_names(target, policy_)) {
    const auto at = std::lower_bound(carried_.begin(), carried_.end(), name.hash);
    if (at != carried_.end() && *at == name.hash) {
      continue;
    }
    carried_.insert(at, name.hash);
    out.push_back(std::move(name));
  }
  return out;
}

}  // namespace rs2
}  // namespace grc
