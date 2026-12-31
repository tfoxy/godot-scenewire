#include "rs_mirror.h"

#include "rs_command_digest.h"
#include "rs_flipbooks.h"
#include "rs_static_textures.h"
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

void Mirror::shader_adopt(std::uint64_t rid, const ShaderCodeInput &code, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || shader_by_rid_.count(rid) != 0) {
    return;  // adoption only ever names a RID the table does not hold
  }
  ++epoch_;
  Shader shader;
  shader.id = next_shader_id_++;
  shader.rid = rid;
  shader.origin = Origin::Adopted;
  take_shader_code(&shader, code, frame);
  shader_by_rid_[rid] = shader.id;
  shaders_.emplace(shader.id, std::move(shader));
}

void Mirror::shader_adopt_refused(std::uint64_t rid, ShaderReason reason, std::uint64_t frame) {
  (void)frame;
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || shader_by_rid_.count(rid) != 0) {
    return;
  }
  ++epoch_;
  Shader shader;
  shader.id = next_shader_id_++;
  shader.rid = rid;
  shader.origin = Origin::Adopted;
  shader.refused = true;
  shader.refused_reason = reason;
  shader_by_rid_[rid] = shader.id;
  shaders_.emplace(shader.id, std::move(shader));
}

void Mirror::material_adopt(std::uint64_t rid, std::uint64_t frame) {
  (void)frame;
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || material_by_rid_.count(rid) != 0) {
    return;
  }
  ++epoch_;
  Material material;
  material.id = next_material_id_++;
  material.rid = rid;
  material.origin = Origin::Adopted;
  material_by_rid_[rid] = material.id;
  materials_.emplace(material.id, std::move(material));
}

bool Mirror::knows_shader(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return shader_by_rid_.count(rid) != 0;
}

bool Mirror::knows_material(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return material_by_rid_.count(rid) != 0;
}

void Mirror::set_material_refs_queue(bool on) {
  std::lock_guard<std::mutex> lock(mutex_);
  material_refs_queue_on_ = on;
  if (!on) {
    material_refs_queue_.clear();
    material_refs_queued_.store(false, std::memory_order_release);
  }
}

void Mirror::queue_material_ref(std::uint64_t item, std::uint64_t material, std::uint64_t shader) {
  if (!material_refs_queue_on_) {
    return;
  }
  material_refs_queue_.push_back(QueuedMaterialRef{item, material, shader});
  material_refs_queued_.store(true, std::memory_order_release);
}

std::uint64_t Mirror::material_refs_scans() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return material_refs_scans_;
}

Mirror::PendingMaterialRefs Mirror::take_pending_material_refs() {
  std::lock_guard<std::mutex> lock(mutex_);
  PendingMaterialRefs out;
  if (material_refs_queue_.empty()) {
    material_refs_queued_.store(false, std::memory_order_release);
    return out;
  }
  std::vector<QueuedMaterialRef> queue;
  queue.swap(material_refs_queue_);
  material_refs_queued_.store(false, std::memory_order_release);
  std::set<std::pair<std::uint64_t, std::uint64_t>> seen_items;  // (item, material)
  std::map<std::uint32_t, std::size_t> by_material;  // material id -> index in out.materials
  std::set<std::pair<std::uint32_t, std::uint64_t>> seen_holders;  // (material id, item)
  for (const QueuedMaterialRef &q : queue) {
    if (q.shader == 0) {
      // An item's own material was unknown: still pending only while the item names it.
      const Item *item = peek_item(q.item);
      if (item != nullptr && item->unknown_material && item->unknown_material_rid == q.material &&
          seen_items.insert({q.item, q.material}).second) {
        out.items.push_back({q.item, q.material});
      }
      continue;
    }
    // A material's shader was unknown: still pending only while it names that shader.
    const auto mid = material_by_rid_.find(q.material);
    if (mid == material_by_rid_.end()) {
      continue;
    }
    const Material *material = materials_.find(mid->second);
    if (material == nullptr || !material->shader_unknown ||
        material->unknown_shader_rid != q.shader) {
      continue;
    }
    auto at = by_material.find(mid->second);
    if (at == by_material.end()) {
      at = by_material.emplace(mid->second, out.materials.size()).first;
      PendingMaterialRefs::MaterialRef ref;
      ref.material = q.material;
      ref.shader = q.shader;
      out.materials.push_back(std::move(ref));
    }
    if (q.item != 0) {
      const Item *item = peek_item(q.item);
      if (item != nullptr && item->state.has_material && item->state.material == mid->second &&
          seen_holders.insert({mid->second, q.item}).second) {
        out.materials[at->second].items.push_back(q.item);
      }
    }
  }
  // A material whose queued entries named no item that still holds it (its shader was set after
  // its items took it): its holders, from one pass over the items. Residual references only.
  std::map<std::uint32_t, std::size_t> unheld;  // material id -> index in out.materials
  for (const auto &entry : by_material) {
    if (out.materials[entry.second].items.empty()) {
      unheld.insert(entry);
    }
  }
  if (!unheld.empty()) {
    ++material_refs_scans_;
    for (const auto &entry : items_.all()) {
      const Item &item = entry.second;
      if (item.rid == 0 || !item.state.has_material) {
        continue;
      }
      const auto at = unheld.find(item.state.material);
      if (at != unheld.end()) {
        out.materials[at->second].items.push_back(item.rid);
      }
    }
  }
  return out;
}

// --- canvas textures (G2d) ------------------------------------------------------------

void Mirror::canvas_texture_create(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped_identity("canvas_texture_create", frame)) {
    return;
  }
  // Only a create that handed back RID() -- the dummy storage's
  // answer -- makes RID() on the /4 geometry ops ambiguous. With the opt-in headless shim
  // every create made while armed
  // carries a private, non-null RID, so RID() can only mean "no texture" and nothing is refused;
  // with the shim off every headless create is RID(), exactly as before.
  if (rid == 0) {
    canvas_texture_created_ = true;
    return;
  }
  const auto stale = texture_by_rid_.find(rid);
  if (stale != texture_by_rid_.end()) {
    retire_texture(stale->second);  // a recycled RID value: the old id is gone
  }
  Texture texture;
  texture.id = next_texture_id_++;
  texture.rid = rid;
  texture.kind = TextureKind::Canvas;
  texture.status = TextureStatus::Ok;
  texture.version = 1;
  // diffuse/filter/repeat default to {null, default, default} (Texture's own defaults).
  texture_by_rid_[rid] = texture.id;
  textures_.emplace(texture.id, std::move(texture));
}

// PM9 (late-arm canvas texture adoption): one entry from the CanvasTexture resource's getters,
// as canvas_texture_create + set_channel + set_filter + set_repeat would have declared it.
void Mirror::canvas_texture_adopt(std::uint64_t rid, std::uint64_t diffuse, std::uint64_t normal,
                                  std::uint64_t specular, std::int32_t filter, std::int32_t repeat,
                                  std::uint64_t frame, const CanvasShading &shading) {
  (void)frame;
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || texture_by_rid_.count(rid) != 0) {
    return;
  }
  ++epoch_;
  Texture texture;
  texture.id = next_texture_id_++;
  texture.rid = rid;
  texture.kind = TextureKind::Canvas;
  texture.version = 1;
  texture.origin = Origin::Adopted;
  // LAR1/PM9: the channels, filter and repeat are the registry's last recorded values or a cached
  // resource's getters (there is no creation copy of a CanvasTexture), so the entry is `current`.
  texture.adopted_content = AdoptedContent::Current;
  if (diffuse != 0) {
    const auto it = texture_by_rid_.find(diffuse);
    texture.has_diffuse = it != texture_by_rid_.end();
    texture.diffuse_id = it != texture_by_rid_.end() ? it->second : 0;
    texture.diffuse_unknown = it == texture_by_rid_.end();
    if (texture.has_diffuse) note_proxy_use(texture.diffuse_id, 0);  // VS2: a proxy's consumer
  }
  texture.normal_set = normal != 0;
  texture.specular_set = specular != 0;
  if (canvas2d_) {
    texture.normal_rid = normal;
    texture.specular_rid = specular;
    texture.maps_set = true;  // version 1 is this entry's: resolving its maps does not move it
    texture.shading = wire_shading(shading);
  }
  if (filter >= 0 && filter <= static_cast<std::int32_t>(Filter::LinearMipmapsAnisotropic)) {
    texture.filter = static_cast<Filter>(filter);
  }
  if (repeat >= 0 && repeat <= static_cast<std::int32_t>(Repeat::Mirror)) {
    texture.repeat = static_cast<Repeat>(repeat);
  }
  settle_canvas_status(&texture);
  texture_by_rid_[rid] = texture.id;
  count_refs(texture, true);
  if (canvas2d_) {
    note_canvas_map(texture, texture.normal_rid);
    note_canvas_map(texture, texture.specular_rid);
  }
  textures_.emplace(texture.id, std::move(texture));
  if (!recover_index_.empty() || !staged_recover_index_.empty())
    resolve_recover_locked(rid, RecoverBy::Adopt);
}

void Mirror::canvas_texture_set_channel(std::uint64_t rid, std::int32_t channel,
                                        std::uint64_t texture_rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_texture_set_channel";
  if (dropped(kOp, frame)) {
    return;
  }
  if (channel < 0 || channel > 2) {
    return;  // out of range: the server's ERR_FAIL_INDEX refuses it too
  }
  Texture *canvas = find_texture(rid);
  if (canvas == nullptr || canvas->kind != TextureKind::Canvas) {
    return;
  }
  bool changed = false;
  if (channel == 0) {  // CANVAS_TEXTURE_CHANNEL_DIFFUSE
    bool has_tex = false;
    std::uint32_t tex_id = 0;
    const bool known = texture_ref(texture_rid, &has_tex, &tex_id);
    const bool new_unknown = !known;
    // Keep the RID even when two unknown bindings have identical wire-visible state.
    // Recovery deduplicates by owner and checks the current binding when the source lands.
    canvas->pending_diffuse_rid = new_unknown ? texture_rid : 0;
    if (new_unknown && staged_recover_index_.count(texture_rid) &&
        staged_refused_.count(texture_rid) == 0)
      note_recover_locked(texture_rid, {canvas->id, 5, kOp});
    const bool new_has_diffuse = known && has_tex;
    const std::uint32_t new_diffuse_id = new_has_diffuse ? tex_id : 0;
    if (canvas->has_diffuse != new_has_diffuse || canvas->diffuse_id != new_diffuse_id ||
        canvas->diffuse_unknown != new_unknown) {
      count_refs(*canvas, false);
      canvas->has_diffuse = new_has_diffuse;
      canvas->diffuse_id = new_diffuse_id;
      count_refs(*canvas, true);
      canvas->diffuse_unknown = new_unknown;
      changed = true;
      if (new_has_diffuse) note_proxy_use(new_diffuse_id, 0);  // VS2: a proxy's consumer
    }
  } else if (!canvas2d_) {  // CANVAS_TEXTURE_CHANNEL_NORMAL / _SPECULAR: only non-null-ness is wire-visible
    const bool non_null = texture_rid != 0;
    bool &flag = channel == 1 ? canvas->normal_set : canvas->specular_set;
    if (flag != non_null) {
      flag = non_null;
      changed = true;
    }
  } else {  // canvas2d: the map itself, resolved by the next snapshot
    std::uint64_t &map = channel == 1 ? canvas->normal_rid : canvas->specular_rid;
    (channel == 1 ? canvas->normal_set : canvas->specular_set) = texture_rid != 0;
    if (map != texture_rid) {
      map = texture_rid;
      canvas->maps_set = true;
      changed = true;
      note_canvas_map(*canvas, texture_rid);
    }
  }
  if (!changed) {
    return;
  }
  canvas->version += 1;
  settle_canvas_status(canvas);
}

// render-stream.md "Textures and variants" reasons: without canvas2d a non-null normal/specular
// channel makes the entry unsupported (canvas-texture-channel); clearing both back to null makes it
// ok again. An unresolvable diffuse RID is unknown-texture, unless a channel reason already applies.
void Mirror::settle_canvas_status(Texture *canvas) const {
  const bool channel = !canvas2d_ && (canvas->normal_set || canvas->specular_set);
  const bool unsupported = channel || canvas->diffuse_unknown;
  canvas->status = unsupported ? TextureStatus::Unsupported : TextureStatus::Ok;
  canvas->has_reason = unsupported;
  canvas->reason = channel ? TextureReason::CanvasTextureChannel : TextureReason::UnknownTexture;
}

// --- canvas2d: maps and shading (render-stream.md "Canvas texture maps") ---------------------

std::array<float, 4> Mirror::wire_shading(const CanvasShading &shading) {
  std::array<float, 4> out = {shading.color[0], shading.color[1], shading.color[2],
                              shading.shininess};
  for (float &value : out) {
    if (!std::isfinite(value)) {
      value = 0.0f;
      if (!shading_nonfinite_logged_) {
        shading_nonfinite_logged_ = true;
        log_line("canvas2d: a canvas texture's specular colour or shininess is not finite; sending 0 for it");
      }
    }
  }
  return out;
}

void Mirror::canvas_texture_set_shading(std::uint64_t rid, const rs2::Color4 &color,
                                        float shininess, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!canvas2d_ || dropped("canvas_texture_set_shading_parameters", frame)) {
    return;
  }
  Texture *canvas = find_texture(rid);
  if (canvas == nullptr || canvas->kind != TextureKind::Canvas) {
    return;
  }
  const std::array<float, 4> value = wire_shading({color, shininess});
  if (std::memcmp(value.data(), canvas->shading.data(), sizeof(float) * value.size()) == 0) {
    return;
  }
  canvas->shading = value;
  canvas->version += 1;
}

void Mirror::note_canvas_map(const Texture &canvas, std::uint64_t rid) {
  mapped_canvases_.insert(canvas.id);  // also for a cleared map: the next snapshot resolves it
  if (rid == 0) {
    return;
  }
  map_rids_.insert(rid);
  const auto found = texture_by_rid_.find(rid);
  if (found != texture_by_rid_.end()) {
    note_proxy_use(found->second, 0);  // VS2: a proxy's consumer
  }
}

std::uint32_t Mirror::map_texture_id(std::uint64_t rid, bool allow_pending) const {
  const auto found = rid != 0 ? texture_by_rid_.find(rid) : texture_by_rid_.end();
  if (found == texture_by_rid_.end()) {
    return 0;
  }
  const auto ready = [this, allow_pending](const Texture *t) {
    return t != nullptr && t->status == TextureStatus::Ok &&
           (allow_pending || pending_ids_.count(t->id) == 0);
  };
  const Texture *texture = textures_.find(found->second);
  if (!ready(texture)) {
    return 0;
  }
  if (texture->kind == TextureKind::Proxy) {
    texture = texture->has_target ? textures_.find(texture->target_id) : nullptr;
    if (!ready(texture)) {
      return 0;
    }
  }
  const bool kind = texture->kind == TextureKind::Image || texture->kind == TextureKind::Placeholder ||
                    texture->kind == TextureKind::Viewport;
  return kind ? found->second : 0;
}

void Mirror::forget_map_rid(std::uint64_t rid) {
  if (rid == 0 || map_rids_.erase(rid) == 0) {
    return;
  }
  ++epoch_;
  ResMap<Texture>::Map &textures = textures_.unmarked();  // resolve_canvas_maps marks what moves
  for (std::uint32_t id : mapped_canvases_) {
    const auto it = textures.find(id);
    if (it == textures.end()) {
      continue;
    }
    Texture &canvas = it->second;
    if (canvas.normal_rid == rid) {
      canvas.normal_rid = 0;
      canvas.normal_set = false;
    }
    if (canvas.specular_rid == rid) {
      canvas.specular_rid = 0;
      canvas.specular_set = false;
    }
  }
}

bool Mirror::resolve_canvas_maps(std::vector<std::uint32_t> *visit) {
  bool missing = false;
  ResMap<Texture>::Map &textures = textures_.unmarked();
  for (auto it = mapped_canvases_.begin(); it != mapped_canvases_.end();) {
    const std::uint32_t id = *it;
    const auto found = textures.find(id);
    if (found == textures.end() || found->second.kind != TextureKind::Canvas ||
        found->second.status == TextureStatus::Freed) {
      it = mapped_canvases_.erase(it);
      continue;
    }
    Texture &canvas = found->second;
    const std::uint32_t normal = map_texture_id(canvas.normal_rid);
    const std::uint32_t specular = map_texture_id(canvas.specular_rid);
    // A map that is itself a canvas texture is not missing: Godot finds no texture for it and uses
    // its default, which is what null says.
    const auto undeliverable = [this](std::uint64_t rid, std::uint32_t resolved) {
      if (rid == 0 || resolved != 0) return false;
      const auto at = texture_by_rid_.find(rid);
      const Texture *map = at != texture_by_rid_.end() ? textures_.find(at->second) : nullptr;
      return map == nullptr || map->kind != TextureKind::Canvas;
    };
    missing = missing || undeliverable(canvas.normal_rid, normal) ||
              undeliverable(canvas.specular_rid, specular);
    if (normal != canvas.normal_id || specular != canvas.specular_id) {
      canvas.normal_id = normal;
      canvas.specular_id = specular;
      if (!canvas.maps_set) {
        canvas.version += 1;  // the map's own state moved: a texture landed, changed or was freed
      }
      const auto at = std::lower_bound(visit->begin(), visit->end(), id);
      if (at == visit->end() || *at != id) {
        visit->insert(at, id);
      }
      ++epoch_;
    }
    canvas.maps_set = false;
    if (canvas.normal_rid == 0 && canvas.specular_rid == 0) {
      it = mapped_canvases_.erase(it);
    } else {
      ++it;
    }
  }
  return missing;
}

void Mirror::canvas_texture_set_filter(std::uint64_t rid, std::int32_t filter,
                                       std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_texture_set_texture_filter";
  if (dropped(kOp, frame)) {
    return;
  }
  Texture *canvas = find_texture(rid);
  if (canvas == nullptr || canvas->kind != TextureKind::Canvas || filter < 0 ||
      filter > static_cast<std::int32_t>(Filter::LinearMipmapsAnisotropic)) {
    return;
  }
  const Filter value = static_cast<Filter>(filter);
  if (canvas->filter == value) {
    return;
  }
  canvas->filter = value;
  canvas->version += 1;
}

void Mirror::canvas_texture_set_repeat(std::uint64_t rid, std::int32_t repeat,
                                       std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_texture_set_texture_repeat";
  if (dropped(kOp, frame)) {
    return;
  }
  Texture *canvas = find_texture(rid);
  if (canvas == nullptr || canvas->kind != TextureKind::Canvas || repeat < 0 ||
      repeat > static_cast<std::int32_t>(Repeat::Mirror)) {
    return;
  }
  const Repeat value = static_cast<Repeat>(repeat);
  if (canvas->repeat == value) {
    return;
  }
  canvas->repeat = value;
  canvas->version += 1;
}

std::uint64_t Mirror::spurious_texture_update(std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  (void)frame;
  for (auto &entry : textures_.unmarked()) {
    Texture &texture = entry.second;
    if (texture.job != nullptr) {
      texture.job->wait();  // G8kw: the sabotage re-copies bytes, so it needs them
      settle(&texture);
    }
    if (texture.kind == TextureKind::Image && texture.status == TextureStatus::Ok &&
        texture.rid != 0 && texture.bytes != nullptr) {
      textures_.mark(entry.first, &texture);  // HC4b
      ++epoch_;
      texture.version += 1;
      texture.bytes = std::make_shared<const PayloadBytes>(*texture.bytes);
      return texture.rid;
    }
  }
  return 0;
}

// --- shaders, materials, item and canvas material state (G55d) -----------------------------------

namespace {

bool shader_mode_from_text(const std::string &text, ShaderMode *out) {
  static const std::pair<const char *, ShaderMode> kModes[] = {
      {"canvas_item", ShaderMode::CanvasItem}, {"spatial", ShaderMode::Spatial},
      {"particles", ShaderMode::Particles},    {"sky", ShaderMode::Sky},
      {"fog", ShaderMode::Fog},
  };
  for (const auto &entry : kModes) {
    if (text == entry.first) {
      *out = entry.second;
      return true;
    }
  }
  return false;
}

bool shader_reason_from_text(const std::string &text, ShaderReason *out) {
  static const std::pair<const char *, ShaderReason> kReasons[] = {
      {"shader-mode", ShaderReason::ShaderMode},
      {"shader-screen-texture", ShaderReason::ShaderScreenTexture},
      {"shader-sdf", ShaderReason::ShaderSdf},
      {"shader-time", ShaderReason::ShaderTime},
      {"shader-global-uniform", ShaderReason::ShaderGlobalUniform},
      {"shader-excluded", ShaderReason::ShaderExcluded},
      {"payload-too-large", ShaderReason::PayloadTooLarge},
      {"payload-unavailable", ShaderReason::PayloadUnavailable},
      {"shader-adopt-include", ShaderReason::ShaderAdoptInclude},
  };
  for (const auto &entry : kReasons) {
    if (text == entry.first) {
      *out = entry.second;
      return true;
    }
  }
  return false;
}

bool shader_use_from_text(const std::string &text, ShaderUse *out) {
  static const std::pair<const char *, ShaderUse> kUses[] = {
      {"global_uniform", ShaderUse::GlobalUniform}, {"instance_uniform", ShaderUse::InstanceUniform},
      {"light", ShaderUse::Light},                  {"screen_texture", ShaderUse::ScreenTexture},
      {"sdf", ShaderUse::Sdf},                      {"time", ShaderUse::Time},
  };
  for (const auto &entry : kUses) {
    if (text == entry.first) {
      *out = entry.second;
      return true;
    }
  }
  return false;
}

bool blend_from_text(const std::string &text, BlendMode *out) {
  static const std::pair<const char *, BlendMode> kModes[] = {
      {"mix", BlendMode::Mix},  {"add", BlendMode::Add},
      {"sub", BlendMode::Sub},  {"mul", BlendMode::Mul},
      {"premul_alpha", BlendMode::PremulAlpha}, {"disabled", BlendMode::Disabled},
  };
  for (const auto &entry : kModes) {
    if (text == entry.first) {
      *out = entry.second;
      return true;
    }
  }
  return false;
}

bool light_from_text(const std::string &text, LightMode *out) {
  static const std::pair<const char *, LightMode> kModes[] = {
      {"normal", LightMode::Normal}, {"unshaded", LightMode::Unshaded},
      {"light_only", LightMode::LightOnly},
  };
  for (const auto &entry : kModes) {
    if (text == entry.first) {
      *out = entry.second;
      return true;
    }
  }
  return false;
}

// rs_variant.h's spelling (a packed array names its element type) -> the wire's VariantType.
bool variant_type_of(const DecodedParam &value, VariantType *out) {
  static const std::pair<const char *, VariantType> kScalars[] = {
      {"nil", VariantType::Nil},
      {"bool", VariantType::Bool},
      {"int", VariantType::Int},
      {"float", VariantType::Float},
      {"vector2", VariantType::Vector2},
      {"vector2i", VariantType::Vector2i},
      {"rect2", VariantType::Rect2},
      {"rect2i", VariantType::Rect2i},
      {"vector3", VariantType::Vector3},
      {"vector3i", VariantType::Vector3i},
      {"transform2d", VariantType::Transform2D},
      {"vector4", VariantType::Vector4},
      {"vector4i", VariantType::Vector4i},
      {"plane", VariantType::Plane},
      {"quaternion", VariantType::Quaternion},
      {"aabb", VariantType::Aabb},
      {"basis", VariantType::Basis},
      {"transform3d", VariantType::Transform3D},
      {"projection", VariantType::Projection},
      {"color", VariantType::Color},
      {"rid", VariantType::Rid},
  };
  static const std::pair<const char *, VariantType> kPacked[] = {
      {"int32", VariantType::PackedInt32Array},     {"int64", VariantType::PackedInt64Array},
      {"float32", VariantType::PackedFloat32Array}, {"float64", VariantType::PackedFloat64Array},
      {"vector2", VariantType::PackedVector2Array}, {"vector3", VariantType::PackedVector3Array},
      {"vector4", VariantType::PackedVector4Array}, {"color", VariantType::PackedColorArray},
  };
  if (value.packed) {
    for (const auto &entry : kPacked) {
      if (value.type == entry.first) {
        *out = entry.second;
        return true;
      }
    }
    return false;
  }
  for (const auto &entry : kScalars) {
    if (value.type == entry.first) {
      *out = entry.second;
      return true;
    }
  }
  return false;
}

// The code a GRP1 payload carries (magic, u32le meta length, meta, then the code to the end).
bool payload_code(const PayloadBytes &payload, std::string *code) {
  if (payload.size() < 12) {
    return false;
  }
  const std::uint32_t meta_len = static_cast<std::uint32_t>(payload[8]) |
                                 (static_cast<std::uint32_t>(payload[9]) << 8) |
                                 (static_cast<std::uint32_t>(payload[10]) << 16) |
                                 (static_cast<std::uint32_t>(payload[11]) << 24);
  const std::size_t start = 12u + static_cast<std::size_t>(meta_len);
  if (start > payload.size()) {
    return false;
  }
  code->assign(reinterpret_cast<const char *>(payload.data()) + start, payload.size() - start);
  return true;
}

// Q3c: true when `code` contains the identifier `fragment` (outside comments, not after `.`) and
// its last non-whitespace character is `}`, whose offset goes to `*close`.
bool perturbable_code(const std::string &code, std::size_t *close) {
  bool has_fragment = false;
  const std::size_t n = code.size();
  std::size_t i = 0;
  char prev = 0;
  while (i < n) {
    const char c = code[i];
    if (c == '/' && i + 1 < n && code[i + 1] == '/') {
      while (i < n && code[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (c == '/' && i + 1 < n && code[i + 1] == '*') {
      const std::size_t end = code.find("*/", i + 2);
      i = end == std::string::npos ? n : end + 2;
      continue;
    }
    const bool start = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
    if (start) {
      std::size_t j = i + 1;
      while (j < n && ((code[j] >= 'A' && code[j] <= 'Z') || (code[j] >= 'a' && code[j] <= 'z') ||
                       (code[j] >= '0' && code[j] <= '9') || code[j] == '_')) {
        ++j;
      }
      if (prev != '.' && code.compare(i, j - i, "fragment") == 0) {
        has_fragment = true;
      }
      prev = 'a';
      i = j;
      continue;
    }
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
      prev = c;
    }
    ++i;
  }
  if (!has_fragment) {
    return false;
  }
  std::size_t last = n;
  while (last > 0) {
    const char c = code[last - 1];
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
      break;
    }
    --last;
  }
  if (last == 0 || code[last - 1] != '}') {
    return false;
  }
  *close = last - 1;
  return true;
}

}  // namespace

bool Mirror::shader_code_of(std::uint64_t rid, std::string *code) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = shader_by_rid_.find(rid);
  if (it == shader_by_rid_.end()) {
    return false;
  }
  const Shader &shader = shaders_.at(it->second);
  return shader.has_code && shader.bytes != nullptr && payload_code(*shader.bytes, code);
}

void Mirror::shader_rebind(std::uint64_t old_rid, std::uint64_t new_rid) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = shader_by_rid_.find(old_rid);
  if (it == shader_by_rid_.end() || new_rid == 0 || shader_by_rid_.count(new_rid) != 0) {
    return;
  }
  const std::uint32_t id = it->second;
  shader_by_rid_.erase(it);
  shader_by_rid_[new_rid] = id;
  shaders_.mut(id)->rid = new_rid;
}

Mirror::Shader *Mirror::find_shader(std::uint64_t rid) {
  const auto it = shader_by_rid_.find(rid);
  return it == shader_by_rid_.end() ? nullptr : shaders_.mut(it->second);  // HC4b: marks
}

stills::Ids Mirror::static_texture_ids(const stills::Binding &binding) const {
  std::lock_guard<std::mutex> lock(mutex_);
  stills::Ids ids;
  ids.item = published_item_id(binding.item_rid);
  const auto material = material_by_rid_.find(binding.material_rid);
  const auto shader = shader_by_rid_.find(binding.shader_rid);
  const auto texture = texture_by_rid_.find(binding.texture_rid);
  if (material != material_by_rid_.end()) ids.material = material->second;
  if (shader != shader_by_rid_.end()) ids.shader = shader->second;
  if (binding.texture_rid && texture != texture_by_rid_.end()) ids.texture = texture->second;
  return ids;
}

std::optional<tweens::Material> Mirror::tween_material(std::uint64_t rid, bool unpublished) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = material_by_rid_.find(rid);
  if (found == material_by_rid_.end() || (!unpublished && !pub_materials_.find(found->second))) return std::nullopt;
  const auto *material = materials_.find(found->second);
  if (!material || !material->rid) return std::nullopt;
  tweens::Material out;
  out.published = pub_materials_.find(found->second) != nullptr;
  out.id = material->id;
  out.shader = material->shader;
  out.supported = material->has_shader && !material->shader_unknown;
  for (const auto &entry : material->params) {
    out.params.emplace(entry.first, entry.second.param);
    if (!entry.second.ok) out.supported = false;
  }
  const auto *shader = shaders_.find(material->shader);
  if (shader) {
    out.shader_version = shader->version;
    const auto wire = wire_shader(*shader);
    out.supported = out.supported && wire.status == rs2::ShaderStatus::Ok &&
        wire.has_mode && wire.mode == rs2::ShaderMode::CanvasItem && !shader->copy.builtin;
  } else out.supported = false;
  return out;
}

Mirror::Material *Mirror::find_material(std::uint64_t rid) {
  const auto it = material_by_rid_.find(rid);
  return it == material_by_rid_.end() ? nullptr : materials_.mut(it->second);  // HC4b: marks
}

void Mirror::take_shader_code(Shader *shader, const ShaderCodeInput &code,
                              std::uint64_t frame) const {
  shader->has_code = true;
  shader->copy = code.copy;
  shader->globals_ready = globals_ready(shader->copy);
  shader->bytes = code.bytes;
  if (perturb_shader_frame_ == 0 || frame < perturb_shader_frame_ || code.copy.builtin ||
      code.bytes == nullptr) {
    return;
  }
  // Q3c (perturb-shader): the recorded code only; the engine and the hook log keep the true code.
  std::string text;
  std::size_t close = 0;
  if (!payload_code(*code.bytes, &text) || !perturbable_code(text, &close)) {
    return;
  }
  text.insert(close, "\tCOLOR.rgb = vec3(1.0) - COLOR.rgb;\n");
  auto payload = std::make_shared<PayloadBytes>(encode_payload(text));
  shader->copy.hash = sha256_hex(payload->data(), payload->size());
  shader->copy.payload_bytes = static_cast<std::int64_t>(payload->size());
  shader->copy.code_bytes = static_cast<std::int64_t>(text.size());
  shader->bytes = std::move(payload);
}

bool Mirror::globals_ready(const ShaderCopy &copy) const {
  if (!copy.globals_parsed || copy.globals.empty()) return false;
  return std::all_of(copy.globals.begin(), copy.globals.end(), [this](const ShaderGlobal &global) {
    const auto it = pub_global_types_.find(global.name);
    return it != pub_global_types_.end() && global.type == global_shader_datatype(it->second);
  });
}

void Mirror::global_texture_gone(std::uint64_t rid) {
  if (globals_.texture_freed(rid)) globals_dirty_ = true;
}

namespace {

// Whether two published globals are the same on the wire, their numbers bit for bit.
bool same_global(const rs2::Param &a, const rs2::Param &b) {
  return a.name == b.name && a.type == b.type && a.n == b.n && a.has_tex == b.has_tex &&
         a.tex == b.tex && a.floats.size() == b.floats.size() &&
         (a.floats.empty() ||
          std::memcmp(a.floats.data(), b.floats.data(), a.floats.size() * sizeof(double)) == 0);
}

}  // namespace

void Mirror::publish_globals() {
  const auto id_of = [this](std::uint64_t rid) -> std::uint32_t {
    const auto it = texture_by_rid_.find(rid);
    return it == texture_by_rid_.end() ? 0 : it->second;
  };
  for (const GlobalSampler &sampler : global_samplers_) {
    if (id_of(sampler.rid) != sampler.id) globals_dirty_ = true;
  }
  if (globals_dirty_) {
    globals_dirty_ = false;
    global_samplers_.clear();
    auto table = std::make_shared<std::vector<rs2::Param>>();
    std::map<std::string, std::int32_t> types;
    for (const std::string &name : globals_.declared()) {
      std::optional<GlobalWire> value = globals_.value(name);
      if (!value) continue;
      rs2::Param param;
      param.name = name;
      param.type = value->type;
      param.n = value->n;
      param.floats = std::move(value->floats);
      if (value->tex_rid != 0) {
        param.has_tex = true;
        param.tex = id_of(value->tex_rid);
        global_samplers_.push_back({value->tex_rid, param.tex});
        if (param.tex == 0) continue;  // no texture table holds it: the global is not known
      }
      types.emplace(name, globals_.known_type(name));
      table->push_back(std::move(param));
    }
    std::sort(table->begin(), table->end(), [](const rs2::Param &a, const rs2::Param &b) {
      return rs2::param_name_less(a.name, b.name);
    });
    static const std::vector<rs2::Param> kNone;
    const std::vector<rs2::Param> &published = pub_globals_ ? *pub_globals_ : kNone;
    if (!std::equal(table->begin(), table->end(), published.begin(), published.end(), same_global)) {
      ++epoch_;
      pub_globals_ = table->empty() ? nullptr : std::move(table);
    }
    if (types != pub_global_types_) {
      std::set<std::string> moved;
      for (const auto &entry : types) {
        const auto was = pub_global_types_.find(entry.first);
        if (was == pub_global_types_.end() || was->second != entry.second) moved.insert(entry.first);
      }
      for (const auto &entry : pub_global_types_) {
        if (types.count(entry.first) == 0) moved.insert(entry.first);
      }
      pub_global_types_ = std::move(types);
      rejudge_global_readers(moved);
    }
  }
  for (const GlobalSampler &sampler : global_samplers_) {
    if (sampler.id != 0) note_proxy_use(sampler.id, 0);  // VS2: an unresolved proxy gains a consumer
  }
}

void Mirror::rejudge_global_readers(const std::set<std::string> &names) {
  ResMap<Shader>::Map &map = shaders_.unmarked();
  for (auto &entry : map) {
    Shader &shader = entry.second;
    const auto &globals = shader.copy.globals;
    if (std::none_of(globals.begin(), globals.end(), [&names](const ShaderGlobal &global) {
          return names.count(global.name) != 0;
        })) {
      continue;
    }
    const std::string before = shader_reason(shader);
    shader.globals_ready = globals_ready(shader.copy);
    if (shader_reason(shader) != before) {
      shader_verdict_changed(shader);
    }
  }
}

void Mirror::shader_verdict_changed(Shader &shader) {
  ++epoch_;
  shaders_.mark(shader.id, &shader);
  ++shader.version;
  GlobalShaderVerdict verdict;
  verdict.shader_rid = shader.rid;
  verdict.material_rids = shader_defaults_changed(shader.id);
  rejudged_.push_back(std::move(verdict));
}

std::vector<GlobalShaderVerdict> Mirror::take_global_shader_verdicts() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<GlobalShaderVerdict> out;
  out.swap(rejudged_);
  for (GlobalShaderVerdict &verdict : out) {
    const auto id = shader_by_rid_.find(verdict.shader_rid);
    if (id == shader_by_rid_.end()) continue;
    const Shader *shader = shaders_.find(id->second);
    if (shader == nullptr) continue;
    verdict.known = true;
    verdict.reason = shader_reason(*shader);
  }
  return out;
}

void Mirror::judge_shader_copy(std::uint64_t rid, ShaderCopy *copy) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (copy->reason != "shader-global-uniform" && copy->reason != "shader-mode") return;
  const auto id = shader_by_rid_.find(rid);
  if (id == shader_by_rid_.end()) return;
  const Shader *shader = shaders_.find(id->second);
  if (shader == nullptr) return;
  copy->reason = shader_reason(*shader);
  copy->status = copy->reason.empty() ? "ok" : "unsupported";
}

std::string Mirror::shader_reason(const Shader &shader) const {
  const ShaderCopy &copy = shader.copy;
  if (copy.status == "ok") return std::string();
  if (pt_options_.enabled && shader.particle_program && copy.mode == "particles") {
    // Only lift the mode refusal. Particle programs cannot use the canvas globals table.
    if (copy.reason == "shader-mode") return {};
    if (copy.reason == "shader-global-uniform") return copy.reason;
  }
  if (!canvas2d_ || !shader.globals_ready || copy.reason != "shader-global-uniform") {
    return copy.reason.empty() ? std::string("payload-unavailable") : copy.reason;
  }
  // The scan's next reason in its order (rs_shader_payload.cpp).
  return copy.mode.empty() || copy.mode == "canvas_item" ? std::string() : "shader-mode";
}

bool Mirror::reads_time(const Shader &shader) const {
  if (shader.refused || !shader.has_code || !shader_reason(shader).empty()) {
    return false;
  }
  ShaderMode mode = ShaderMode::CanvasItem;
  if (!shader_mode_from_text(shader.copy.mode, &mode)) {
    return false;
  }
  if (!shader.copy.builtin && shader_policy_ == ShaderPolicy::Exclude) {
    return false;
  }
  return std::find(shader.copy.uses.begin(), shader.copy.uses.end(), "time") !=
         shader.copy.uses.end();
}

ShaderEntry Mirror::wire_shader(const Shader &shader) const {
  ShaderEntry out;
  out.id = shader.id;
  out.origin = shader.origin;
  out.version = shader.version;
  for (const auto &entry : shader.default_textures) {
    DefaultTextureRef ref;
    ref.name = entry.first.first;
    ref.index = entry.first.second;
    ref.tex = entry.second;
    out.default_textures.push_back(std::move(ref));
  }
  if (shader.refused) {
    // G8m (Q5): an adopted shader whose code could not be recovered keeps the no-code shape.
    out.status = ShaderStatus::Unsupported;
    out.has_reason = true;
    out.reason = shader.refused_reason;
    return out;
  }
  if (!shader.has_code) {
    return out;  // render-stream.md "Shaders and materials": mode, source, hash null, payload_bytes 0
  }
  const ShaderCopy &copy = shader.copy;
  ShaderMode mode = ShaderMode::CanvasItem;
  if (!shader_mode_from_text(copy.mode, &mode)) {
    // Code with no (or no known) `shader_type`: GLES3 derives no mode from it and draws the
    // material as none (g3ms.h:651-658). The wire has no spelling for that mode, so the entry keeps
    // the no-code shape and is refused with shader-mode (G55d decision; never seen in a fixture).
    out.status = ShaderStatus::Unsupported;
    out.has_reason = true;
    out.reason = ShaderReason::ShaderMode;
    return out;
  }
  out.has_mode = true;
  out.mode = mode;
  out.has_source = true;
  out.source = ShaderSource::Payload;
  out.has_hash = !copy.hash.empty();
  out.hash = copy.hash;
  out.payload_bytes = static_cast<std::uint64_t>(std::max<std::int64_t>(copy.payload_bytes, 0));
  if (copy.builtin) {
    BuiltinCanvasItemMaterial builtin;
    if (blend_from_text(copy.builtin_blend_mode, &builtin.blend_mode) &&
        light_from_text(copy.builtin_light_mode, &builtin.light_mode)) {
      builtin.particles_animation = copy.builtin_particles_animation;
      out.has_builtin = true;
      out.builtin = builtin;
    }
  }
  for (const std::string &use : copy.uses) {
    ShaderUse value;
    if (shader_use_from_text(use, &value)) {
      out.uses.push_back(value);
    }
  }
  std::sort(out.uses.begin(), out.uses.end(), [](ShaderUse a, ShaderUse b) {
    return std::string(to_wire(a)) < std::string(to_wire(b));
  });
  out.uses.erase(std::unique(out.uses.begin(), out.uses.end()), out.uses.end());
  if (const std::string reason = shader_reason(shader); !reason.empty()) {
    out.status = ShaderStatus::Unsupported;
    out.has_reason = true;
    if (!shader_reason_from_text(reason, &out.reason)) {
      out.reason = ShaderReason::PayloadUnavailable;
    }
  }
  // Legacy params and exclude preserve engine-generated CanvasItemMaterial code.
  if (!out.has_builtin && shader_policy_ != ShaderPolicy::Source) {
    out.source = ShaderSource::Withheld;
    if (shader_policy_ == ShaderPolicy::Exclude && out.status == ShaderStatus::Ok) {
      out.status = ShaderStatus::Unsupported;
      out.has_reason = true;
      out.reason = ShaderReason::ShaderExcluded;
    }
  }
  if (shader.has_ppm && pt_options_.enabled && mode == ShaderMode::Particles) {
    // A resolved particle process material supplies its builtin even when source is withheld.
    out.status = ShaderStatus::Ok;
    out.has_reason = false;
    out.source = ShaderSource::Payload;
    out.has_ppm = true;
    out.ppm = shader.ppm;
  }
  // Apply last: both canvas templates and resolved process materials otherwise carry code.
  if (shader_policy_ == ShaderPolicy::ParametersOnly) {
    out.source = ShaderSource::Withheld;
  }
  return out;
}

bool Mirror::unresolved_shader_defaults(const Material &material) const {
  const auto *shader = material.has_shader ? shaders_.find(material.shader) : nullptr;
  return shader != nullptr && !shader->unresolvable_defaults.empty();
}

std::vector<std::uint64_t> Mirror::shader_defaults_changed(std::uint32_t shader) {
  std::vector<std::uint64_t> changed;
  // A default's resolvability changes the material entry even though no material setter ran.
  // Propagate at the mutation, like shader free, so idle snapshots need no additional walk.
  for (auto &entry : materials_.unmarked()) {
    Material &material = entry.second;
    if (material.has_shader && material.shader == shader) {
      materials_.mark(entry.first, &material);
      ++material.version;
      changed.push_back(material.rid);
    }
  }
  return changed;
}

MaterialEntry Mirror::wire_material(const Material &material) const {
  MaterialEntry out;
  out.id = material.id;
  out.origin = material.origin;
  out.version = material.version;
  out.has_shader = material.has_shader;
  out.shader = material.shader;
  if (material.shader_unknown) {
    out.status = MaterialStatus::Unsupported;
    out.has_reason = true;
    out.reason = MaterialReason::UnknownShader;
  } else if (unresolved_shader_defaults(material)) {
    out.status = MaterialStatus::Unsupported;
    out.has_reason = true;
    out.reason = MaterialReason::UnknownTexture;
  }
  const Material::WireParams &wire = wire_params(material);
  out.params = wire.params;
  if (wire.unsupported && out.status == MaterialStatus::Ok) {
    out.status = MaterialStatus::Unsupported;
    out.has_reason = true;
    out.reason = wire.reason;
  }
  return out;
}

const Mirror::Material::WireParams &Mirror::wire_params(const Material &material) {
  Material::WireParams &wire = material.wire;
  if (wire.version == material.version) {
    return wire;
  }
  std::vector<Param> params;
  params.reserve(material.params.size());
  wire.unsupported = false;
  wire.reason = MaterialReason::ParamType;
  wire.textures.clear();
  for (const auto &entry : material.params) {
    const MaterialParam &param = entry.second;
    if (param.ok) {
      params.push_back(param.param);
      if (param.param.has_tex) {
        wire.textures.push_back(param.param.tex);
      }
    } else if (!wire.unsupported) {
      wire.unsupported = true;
      wire.reason = param.reason;
    }
  }
  wire.params = std::move(params);
  wire.version = material.version;
  return wire;
}

bool Mirror::to_param(const std::string &name, const DecodedParam &value, Param *out,
                      MaterialReason *reason) const {
  out->name = name;
  if (value.status != "ok") {
    *reason = value.reason == "param-range" ? MaterialReason::ParamRange : MaterialReason::ParamType;
    return false;
  }
  VariantType type;
  if (!variant_type_of(value, &type)) {
    *reason = MaterialReason::ParamType;
    return false;
  }
  out->type = type;
  out->n = static_cast<std::int32_t>(value.n);
  out->has_tex = false;
  out->tex = 0;
  out->floats.clear();
  if (type == VariantType::Rid) {
    out->n = 1;
    const auto it = texture_by_rid_.find(value.tex_rid);
    if (value.tex_rid == 0 || it == texture_by_rid_.end()) {
      *reason = MaterialReason::UnknownTexture;
      return false;
    }
    out->has_tex = true;
    out->tex = it->second;
    return true;
  }
  if (type == VariantType::Nil) {
    out->n = 1;
    return true;
  }
  const std::size_t want =
      static_cast<std::size_t>(value.n) * static_cast<std::size_t>(variant_components(type));
  if (value.f.size() != want) {
    *reason = MaterialReason::ParamType;
    return false;
  }
  out->floats = value.f;
  return true;
}

std::uint32_t Mirror::effective_material(const Item &item, bool *cyclic) const {
  // D9 (renderer_canvas_cull.cpp:2514-2525): own material, or the item parent's while
  // use_parent_material chains up; a top-level item keeps its own.
  std::uint32_t material = item.state.has_material ? item.state.material : 0;
  if (!item.state.use_parent_material) {
    return material;
  }
  ParentRef parent = item.state.parent;
  std::size_t guard = 0;
  while (parent.kind == ParentKind::Item) {
    if (guard++ == items_.size()) {
      // More steps than items: the parents form a cycle, and where the walk stops depends on how
      // many items there are.
      if (cyclic != nullptr) {
        *cyclic = true;
      }
      break;
    }
    const Item *found = items_.find(parent.id);
    if (found == nullptr) {
      break;
    }
    const ItemState &p = found->state;
    material = p.has_material ? p.material : 0;
    if (!p.use_parent_material) {
      break;
    }
    parent = p.parent;
  }
  return material;
}

bool Mirror::material_unsupported(std::uint32_t material_id) const {
  const auto it = materials_.all().find(material_id);
  if (it == materials_.all().end()) {
    return false;
  }
  const Material &material = it->second;
  const auto texture_unsupported = [this](std::uint32_t tex) {
    const auto t = textures_.all().find(tex);
    return t != textures_.all().end() &&
           (t->second.status == TextureStatus::Unsupported || pending_ids_.count(tex) != 0);
  };
  // wire_material()'s status without building the entry.
  const Material::WireParams &wire = wire_params(material);
  if (material.shader_unknown || wire.unsupported) {
    return true;
  }
  for (std::uint32_t tex : wire.textures) {
    if (texture_unsupported(tex)) {
      return true;
    }
  }
  if (material.has_shader) {
    const auto s = shaders_.all().find(material.shader);
    if (s != shaders_.all().end()) {
      if (wire_shader(s->second).status == ShaderStatus::Unsupported ||
          !s->second.unresolvable_defaults.empty()) {
        return true;
      }
      for (const auto &entry : s->second.default_textures) {
        if (texture_unsupported(entry.second)) {
          return true;
        }
      }
    }
  }
  return false;
}

void Mirror::shader_create(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || dropped_identity("shader_create", frame)) {
    return;
  }
  Shader shader;
  shader.id = next_shader_id_++;
  shader.rid = rid;
  shader_by_rid_[rid] = shader.id;
  shaders_.emplace(shader.id, std::move(shader));
}

void Mirror::shader_create_from_code(std::uint64_t rid, const ShaderCodeInput &code,
                                     std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || dropped_identity("shader_create_from_code", frame)) {
    return;
  }
  Shader shader;
  shader.id = next_shader_id_++;
  shader.rid = rid;
  take_shader_code(&shader, code, frame);
  shader_by_rid_[rid] = shader.id;
  shaders_.emplace(shader.id, std::move(shader));
}

void Mirror::shader_set_code(std::uint64_t rid, const ShaderCodeInput &code, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped_identity("shader_set_code", frame)) {
    return;
  }
  Shader *shader = find_shader(rid);
  if (shader == nullptr) {
    ++stats_.material_unknown;
    return;
  }
  const bool was_particles = shader->copy.mode == "particles";
  take_shader_code(shader, code, frame);
  ++shader->version;
  // A code edit can change the mode without rebinding the material or redrawing the item.
  if (ppm_queue_on_ && !was_particles && shader->copy.mode == "particles" &&
      !shader->particle_program && !shader->has_ppm) {
    for (const auto &entry : particles_) {
      const Particles &p = entry.second;
      if (p.freed || p.material_id == 0) continue;
      const Material *material = materials_.find(p.material_id);
      if (material && material->has_shader && material->shader == shader->id) {
        queue_ppm(p.id, 0);
      }
    }
  }
}

void Mirror::shader_set_default_texture_parameter(std::uint64_t rid, const std::string &name,
                                                  std::uint64_t texture, std::int32_t index,
                                                  std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped_identity("shader_set_default_texture_parameter", frame)) {
    return;
  }
  Shader *shader = find_shader(rid);
  if (shader == nullptr) {
    ++stats_.material_unknown;
    return;
  }
  const auto key = std::make_pair(name, index);
  const bool was_unresolved = !shader->unresolvable_defaults.empty();
  if (const auto held = shader->default_textures.find(key);
      held != shader->default_textures.end()) {
    refs_.textures.count(held->second, false);
    shader->default_textures.erase(held);
  }
  shader->unresolvable_defaults.erase(key);
  if (texture != 0) {
    const auto it = texture_by_rid_.find(texture);
    if (it != texture_by_rid_.end()) {
      shader->default_textures[key] = it->second;
      refs_.textures.count(it->second, true);
    } else {
      shader->unresolvable_defaults[key] = texture;
      if (recover_commands_) note_recover_locked(texture, {shader->id, 2, nullptr});
    }
  }
  ++shader->version;
  if (was_unresolved != !shader->unresolvable_defaults.empty()) {
    shader_defaults_changed(shader->id);
  }
}

void Mirror::material_create(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || dropped_identity("material_create", frame)) {
    return;
  }
  Material material;
  material.id = next_material_id_++;
  material.rid = rid;
  material_by_rid_[rid] = material.id;
  materials_.emplace(material.id, std::move(material));
}

void Mirror::material_create_from_shader(std::uint64_t rid, std::uint64_t shader,
                                         std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || dropped_identity("material_create_from_shader", frame)) {
    return;
  }
  Material material;
  material.id = next_material_id_++;
  material.rid = rid;
  if (shader != 0) {
    const auto it = shader_by_rid_.find(shader);
    if (it != shader_by_rid_.end()) {
      material.has_shader = true;
      material.shader = it->second;
    } else {
      material.shader_unknown = true;
      material.unknown_shader_rid = shader;
      queue_material_ref(0, rid, shader);  // LAR3
    }
  }
  material_by_rid_[rid] = material.id;
  materials_.emplace(material.id, std::move(material));
}

void Mirror::material_set_shader(std::uint64_t rid, std::uint64_t shader, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped_identity("material_set_shader", frame)) {
    return;
  }
  Material *material = find_material(rid);
  if (material == nullptr) {
    ++stats_.material_unknown;
    return;
  }
  material->has_shader = false;
  material->shader = 0;
  material->shader_unknown = false;
  material->unknown_shader_rid = 0;
  if (shader != 0) {
    const auto it = shader_by_rid_.find(shader);
    if (it != shader_by_rid_.end()) {
      material->has_shader = true;
      material->shader = it->second;
    } else {
      material->shader_unknown = true;
      material->unknown_shader_rid = shader;
      queue_material_ref(0, rid, shader);  // LAR3
    }
  }
  ++material->version;
  if (ppm_queue_on_ && !particles_.empty()) {
    ppm_queue_materials_.push_back(material->id);  // LAR4: its emitters' needs may have changed
    ppm_queued_.store(true, std::memory_order_release);
  }
}

void Mirror::material_set_param(std::uint64_t rid, const std::string &name,
                                const DecodedParam &value, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped_identity("material_set_param", frame)) {
    return;
  }
  Material *material = find_material(rid);
  if (material == nullptr) {
    ++stats_.material_unknown;
    return;
  }
  if (value.type == "object") {
    return;  // D6: GLES3 rejects an OBJECT value (g3ms.cpp:2463); no change, no version
  }
  if (!value.packed && (value.type == "nil" || (value.type == "rid" && value.status == "ok" &&
                                                value.tex_rid == 0))) {
    // D6: NIL erases (g3ms.cpp:2460-2461). RID() is erased too: GLES3 then falls back to the
    // shader's default texture exactly as for an unset sampler (g3ms.cpp:2302-2326).
    if (const auto held = material->params.find(name); held != material->params.end()) {
      if (held->second.ok) {
        count_refs(held->second.param, false);
      }
      material->params.erase(held);
    }
    ++material->version;
    return;
  }
  MaterialParam param;
  param.ok = to_param(name, value, &param.param, &param.reason);
  if (!param.ok && param.reason == MaterialReason::UnknownTexture &&
      value.type == "rid" && value.tex_rid != 0 && recover_on_) {
    param.unknown_tex_rid = value.tex_rid;
    note_recover_locked(value.tex_rid, {material->id, 0, nullptr});
  }
  if (!param.ok && value.type == "array" && value.array_form) {
    // Carry the packed form GLES3 converts the Array to.
    DecodedParam packed;
    packed.type = value.array_type;
    packed.packed = true;
    packed.n = value.array_n;
    packed.f = value.array_f;
    MaterialReason ignored = MaterialReason::ParamType;
    Param converted;
    if (to_param(name, packed, &converted, &ignored)) {
      param.ok = true;
      param.param = std::move(converted);
    }
  }
  if (param.ok && param.param.has_tex) note_proxy_use(param.param.tex, 0);  // VS2: no item
  MaterialParam &slot = material->params[name];
  if (slot.ok) {
    count_refs(slot.param, false);  // a new slot names nothing
  }
  slot = std::move(param);
  if (slot.ok) {
    count_refs(slot.param, true);
  }
  ++material->version;
}

bool Mirror::set_material(std::uint64_t rid, std::uint64_t material, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_material", frame)) {
    return false;
  }
  Item *item = item_for(rid, "canvas_item_set_material", frame);
  if (item == nullptr) {
    return false;
  }
  // HC1: setting the material the item already holds gives the adoption pass nothing new, so it
  // leaves the epoch (and everything else) alone. A set that changes nothing is also what the
  // lines below would rebuild identically.
  if (material != 0) {
    const auto held = material_by_rid_.find(material);
    if (held != material_by_rid_.end()
            ? (item->state.has_material && item->state.material == held->second &&
               !item->unknown_material)
            : (item->unknown_material && item->unknown_material_rid == material &&
               !item->state.has_material)) {
      return item->unknown_material;
    }
  }
  // D9: item state, never content_version (ci.cpp:1169-1177).
  item->state.has_material = false;
  item->state.material = 0;
  item->unknown_material = false;
  item->unknown_material_rid = 0;
  if (material != 0) {
    const auto it = material_by_rid_.find(material);
    if (it != material_by_rid_.end()) {
      item->state.has_material = true;
      item->state.material = it->second;
      // G8m: an assignment may give a material with an unknown shader its first item (LAR3: queued).
      if (material_refs_queue_on_) {
        const Material *held = materials_.find(it->second);
        if (held != nullptr && held->shader_unknown && held->unknown_shader_rid != 0) {
          queue_material_ref(rid, material, held->unknown_shader_rid);
        }
      }
    } else {
      item->unknown_material = true;
      item->unknown_material_rid = material;
      queue_material_ref(rid, material, 0);  // LAR3
      return true;
    }
  }
  return false;
}

void Mirror::set_use_parent_material(std::uint64_t rid, bool enable, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_use_parent_material", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_use_parent_material", frame)) {
    item->state.use_parent_material = enable;
  }
}

void Mirror::set_canvas_group_mode(std::uint64_t rid, std::int32_t mode, float clear_margin,
                                   bool fit_empty, float fit_margin, bool blur_mipmaps,
                                   std::uint64_t frame) {
  if (mode < 0 || mode > 3) {
    return;  // unreachable from scene code; the hook counts it
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_canvas_group_mode", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_canvas_group_mode", frame)) {
    // renderer_canvas_cull.cpp:2015-2033: DISABLED frees the group (nothing of the call is kept);
    // any other mode replaces the whole state.
    CanvasGroupState group;
    if (mode != 0) {
      group.mode = static_cast<CanvasGroupMode>(mode);
      group.clear_margin = clear_margin;
      group.fit_empty = fit_empty;
      group.fit_margin = fit_margin;
      group.blur_mipmaps = blur_mipmaps;
    }
    item->state.canvas_group = group;
    if (repeat_sources_ != 0) {
      repeat_mark(item->state.id);
    }
  }
}

void Mirror::set_copy_to_backbuffer(std::uint64_t rid, bool enable, const Rect4 &rect,
                                    std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_copy_to_backbuffer", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_copy_to_backbuffer", frame)) {
    // renderer_canvas_cull.cpp:1871-1886: disabling frees the copy (the rect is not kept).
    item->state.copy_to_backbuffer = enable;
    item->state.copy_to_backbuffer_rect = enable ? rect : kZeroRect;
  }
}

void Mirror::set_use_identity_transform(std::uint64_t rid, bool enable, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (const Item *known = peek_item(rid);
      known != nullptr && known->state.use_identity_transform == enable) {
    // A call that changes nothing moves no epoch: CPUParticles2D's constructor sends false to
    // every emitter, a local one included, and that must not publish a frame.
    return;
  }
  if (dropped("canvas_item_set_use_identity_transform", frame)) {
    return;
  }
  if (Item *item = item_for(rid, "canvas_item_set_use_identity_transform", frame)) {
    item->state.use_identity_transform = enable;
    if (item->repeated) {
      repeat_mark(item->state.id);
    }
  }
}

void Mirror::set_instance_shader_parameter(std::uint64_t rid, const std::string &name,
                                           const DecodedParam &value, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropped("canvas_item_set_instance_shader_parameter", frame)) {
    return;
  }
  Item *item = item_for(rid, "canvas_item_set_instance_shader_parameter", frame);
  if (item == nullptr) {
    return;
  }
  if (value.type == "object") {
    return;  // iu.cpp:112: an OBJECT is rejected
  }
  Param param;
  MaterialReason reason;
  if (const auto held = item->instance_params.find(name); held != item->instance_params.end()) {
    count_refs(held->second, false);
    item->instance_params.erase(held);
  }
  item->instance_param_unsupported.erase(name);
  // Q3b: NIL is kept as type nil and replayed as such (the server then restores its default).
  // A rid names the texture table like a material parameter; an unresolvable one is a param-type
  // entry (the wire has no instance-level unknown-texture reason).
  if (to_param(name, value, &param, &reason)) {
    if (param.has_tex) note_proxy_use(param.tex, item->rid);  // VS2: a proxy's consumer
    count_refs(param, true);
    item->instance_params[name] = std::move(param);
  } else {
    const bool pending = recover_commands_ && value.type == "rid" &&
                         reason == MaterialReason::UnknownTexture;
    item->instance_param_unsupported[name] = pending ? value.tex_rid : 0;
    if (pending) note_recover_locked(value.tex_rid,
        {item->state.id, 3, "canvas_item_set_instance_shader_parameter"});
  }
  item->state.instance_params.clear();
  for (const auto &entry : item->instance_params) {
    item->state.instance_params.push_back(entry.second);
  }
}

void Mirror::canvas_set_modulate(std::uint64_t canvas, const Color4 &color, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_set_modulate";
  if (dropped(kOp, frame)) {
    return;
  }
  const auto it = canvas_by_rid_.find(canvas);
  if (it == canvas_by_rid_.end()) {
    unknown(canvas, kOp, frame);
    return;
  }
  canvases_.at(it->second).state.modulate = color;
}

Mirror::LightRec *Mirror::light_for(std::uint64_t rid, const char *op, std::uint64_t frame) {
  if (canvas2d_ < 3 || dropped(op, frame)) return nullptr;
  const auto it = lights_.find(rid);
  return it == lights_.end() || it->second.entry.id == 0 ? nullptr : &it->second;
}

bool Mirror::knows_created_light(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = lights_.find(rid);
  return it != lights_.end() && it->second.entry.id != 0;
}

void Mirror::canvas_light_create(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (canvas2d_ < 3 || rid == 0 || dropped_identity("canvas_light_create", frame)) return;
  LightRec light;
  light.entry.id = next_light_id_++;
  lights_.emplace(rid, light);
}

void Mirror::light_texture_ref(LightRec &light, std::uint32_t id) {
  if (light.entry.texture == id) return;
  if (light.entry.texture != 0) refs_.textures.count(light.entry.texture, false);
  light.entry.texture = id;
  if (id != 0) refs_.textures.count(id, true);
}

void Mirror::light_attach(LightRec &light, std::uint64_t rid, std::uint32_t canvas) {
  if (light.entry.canvas != 0) {
    auto &sets = canvas_lights_.at(light.entry.canvas);
    auto &set = light.directional ? sets.directional : sets.points;
    const auto at = std::find(set.begin(), set.end(), rid);
    if (at != set.end()) {
      // HashSet keeps its iteration order in a contiguous key array. Erase fills
      // the hole with the last key before shrinking the array.
      *at = set.back();
      set.pop_back();
    }
    if (sets.points.empty() && sets.directional.empty()) canvas_lights_.erase(light.entry.canvas);
  }
  light.entry.canvas = canvas;
  if (canvas != 0) {
    auto &sets = canvas_lights_[canvas];
    auto &set = light.directional ? sets.directional : sets.points;
    set.push_back(rid);
  } else {
    light_texture_ref(light, 0);
  }
}

void Mirror::light_reports(const LightRec &light) {
  if (light.entry.id == 0 || !light.enabled || light.entry.canvas == 0) return;
  if (light.directional) {
    session_unsupported("canvas_light_set_mode", UnsupportedReason::CanvasLightDirectional);
  } else if (light.shadow && light.texture_rid != 0 && map_texture_id(light.texture_rid) != 0 &&
             !light_texture_pending(light.texture_rid) &&
             std::all_of(light.entry.floats.begin(), light.entry.floats.end(),
                         [](float value) { return std::isfinite(value); })) {
    session_unsupported("canvas_light_set_shadow_enabled", UnsupportedReason::CanvasLightShadow);
  }
}

void Mirror::canvas_light_attach_to_canvas(std::uint64_t light, std::uint64_t canvas,
                                           std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_light_attach_to_canvas";
  if (dropped(kOp, frame)) return;
  if (canvas2d_ < 3) {
    if (canvas != 0) session_unsupported(kOp, UnsupportedReason::CanvasLight);
    return;
  }
  const auto target = canvas_by_rid_.find(canvas);
  const std::uint32_t id = target == canvas_by_rid_.end() ? 0 : target->second;
  // The zero RID is the adoption marker, never an engine set member.
  if (light == 0) {
    if (canvas != 0) session_unsupported(kOp, UnsupportedReason::CanvasLight);
    return;
  }
  // A pre-arm light has no wire ID, but occupies an engine set slot until
  // erased, moved or freed. Its presence affects the order of other lights.
  LightRec &record = lights_[light];
  if (record.entry.id == 0 && id != 0) session_unsupported(kOp, UnsupportedReason::CanvasLight);
  light_attach(record, light, id);
  light_reports(record);
}

void Mirror::canvas_light_set_mode(std::uint64_t rid, int mode, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (canvas2d_ < 3 || rid == 0 || dropped("canvas_light_set_mode", frame)) return;
  LightRec &light = lights_[rid];
  if (light.directional == (mode != 0)) return;
  const std::uint32_t canvas = light.entry.canvas;
  light_attach(light, rid, 0);
  light.directional = mode != 0;
  light_attach(light, rid, canvas);
  light_reports(light);
}

void Mirror::canvas_light_set_enabled(std::uint64_t rid, bool enabled, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_enabled", frame)) {
    light->enabled = enabled;
    if (!enabled) light_texture_ref(*light, 0);
    light_reports(*light);
  }
}

void Mirror::canvas_light_set_texture(std::uint64_t rid, std::uint64_t texture, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_texture", frame)) {
    if (light->texture_rid != texture) {
      light_texture_ref(*light, 0);
      light->texture_rid = texture;
      const auto found = texture_by_rid_.find(texture);
      if (found != texture_by_rid_.end()) note_proxy_use(found->second, 0);
    }
    light_reports(*light);
  }
}

void Mirror::canvas_light_set_shadow_enabled(std::uint64_t rid, bool enabled, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_shadow_enabled", frame)) {
    light->shadow = enabled;
    light_reports(*light);
  }
}

void Mirror::canvas_light_set_texture_scale(std::uint64_t rid, float scale, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_texture_scale", frame)) {
    light->entry.floats[12] = scale;
  }
}

void Mirror::canvas_light_set_transform(std::uint64_t rid, const Xform &value, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_transform", frame)) {
    std::copy(value.begin(), value.end(), light->entry.floats.begin());
  }
}

void Mirror::canvas_light_set_texture_offset(std::uint64_t rid, float x, float y, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_texture_offset", frame)) {
    light->entry.floats[13] = x;
    light->entry.floats[14] = y;
  }
}

void Mirror::canvas_light_set_color(std::uint64_t rid, const Color4 &value, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_color", frame)) {
    std::copy(value.begin(), value.end(), light->entry.floats.begin() + 6);
  }
}

void Mirror::canvas_light_set_height(std::uint64_t rid, float height, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_height", frame)) {
    light->entry.floats[11] = height;
  }
}

void Mirror::canvas_light_set_energy(std::uint64_t rid, float energy, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_energy", frame)) {
    light->entry.floats[10] = energy;
  }
}

void Mirror::canvas_light_set_z_range(std::uint64_t rid, int minimum, int maximum, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_z_range", frame)) {
    light->entry.z = {minimum, maximum};
  }
}

void Mirror::canvas_light_set_layer_range(std::uint64_t rid, int minimum, int maximum, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_layer_range", frame)) {
    light->entry.layers = {minimum, maximum};
  }
}

void Mirror::canvas_light_set_item_cull_mask(std::uint64_t rid, std::uint32_t mask, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_item_cull_mask", frame)) {
    light->entry.item_mask = mask;
  }
}

void Mirror::canvas_light_set_blend_mode(std::uint64_t rid, int blend, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (LightRec *light = light_for(rid, "canvas_light_set_blend_mode", frame)) {
    light->entry.blend = blend;
  }
}

void Mirror::canvas_item_set_light_mask(std::uint64_t rid, std::uint32_t mask,
                                        std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_item_set_light_mask";
  if (canvas2d_ < 3 || dropped(kOp, frame)) return;
  if (Item *item = item_for(rid, kOp, frame)) item->state.light_mask = mask;
}

void Mirror::adopted_light_mask(std::uint32_t mask) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (canvas2d_ >= 3 && mask != 1)
    session_unsupported("canvas_light_attach_to_canvas", UnsupportedReason::CanvasLight);
}

bool Mirror::light_free(std::uint64_t rid) {
  const auto it = lights_.find(rid);
  if (it == lights_.end()) return false;
  light_attach(it->second, rid, 0);
  lights_.erase(it);
  return true;
}

void Mirror::light_canvas_free(std::uint32_t canvas) {
  const auto it = canvas_lights_.find(canvas);
  if (it != canvas_lights_.end()) {
    for (const auto *set : {&it->second.points, &it->second.directional}) {
      for (std::uint64_t rid : *set) {
        auto &light = lights_.at(rid);
        light.entry.canvas = 0;
        light_texture_ref(light, 0);
      }
    }
    canvas_lights_.erase(it);
  }
  for (auto &viewport : light_viewport_canvases_) std::erase(viewport.second, canvas);
  light_canvas_first_attach_.erase(canvas);
}

void Mirror::light_viewport_attach(std::uint64_t viewport, std::uint32_t canvas) {
  auto &order = light_viewport_canvases_[viewport];
  if (std::find(order.begin(), order.end(), canvas) != order.end()) return;
  order.push_back(canvas);
  if (!light_canvas_first_attach_.contains(canvas))
    light_canvas_first_attach_.emplace(canvas, next_light_canvas_attach_++);
}

void Mirror::light_viewport_remove(std::uint64_t viewport, std::uint32_t canvas) {
  const auto it = light_viewport_canvases_.find(viewport);
  if (it != light_viewport_canvases_.end()) std::erase(it->second, canvas);
}

bool Mirror::light_texture_pending(std::uint64_t rid) const {
  if (staged_recover_index_.count(rid) != 0 && !staged_refused_.contains(rid)) return true;
  const auto mapping = texture_by_rid_.find(rid);
  if (mapping == texture_by_rid_.end()) return false;
  if (pending_ids_.contains(mapping->second)) return true;
  const Texture *texture = textures_.find(mapping->second);
  if (texture && texture->kind == TextureKind::Proxy && texture->has_target) {
    if (pending_ids_.contains(texture->target_id)) return true;
    texture = textures_.find(texture->target_id);
  }
  return publish_pending_ && texture && texture->job && !texture->published_ok;
}

void Mirror::publish_lights(Snapshot &out, Captured *once, OnceIncomplete *incomplete) {
  // The root first, then other viewport canvases by first attachment, then
  // canvases held by none, in creation order. The sets within each canvas keep
  // the engine's point-light iteration order.
  std::vector<std::uint32_t> order;
  std::set<std::uint32_t> seen;
  const auto root = light_viewport_canvases_.find(root_viewport_rid_);
  if (root != light_viewport_canvases_.end()) {
    order = root->second;
    seen.insert(order.begin(), order.end());
  }
  std::vector<std::uint32_t> others;
  for (const auto &viewport : light_viewport_canvases_) {
    if (viewport.first == root_viewport_rid_) continue;
    for (std::uint32_t canvas : viewport.second) {
      if (seen.insert(canvas).second) others.push_back(canvas);
    }
  }
  std::sort(others.begin(), others.end(), [&](std::uint32_t a, std::uint32_t b) {
    return light_canvas_first_attach_.at(a) < light_canvas_first_attach_.at(b);
  });
  order.insert(order.end(), others.begin(), others.end());
  for (const auto &canvas : canvases_) {
    if (seen.insert(canvas.first).second) order.push_back(canvas.first);
  }

  std::map<std::uint32_t, std::uint32_t> listed;
  for (std::uint32_t canvas : order) {
    const auto it = canvas_lights_.find(canvas);
    if (it == canvas_lights_.end()) continue;
    for (std::uint64_t rid : it->second.points) {
      auto &light = lights_.at(rid);
      if (light.entry.id == 0) continue;
      const std::uint32_t texture = light.enabled ? map_texture_id(light.texture_rid) : 0;
      if (light.enabled && light.texture_rid != 0 && texture == 0 &&
          !light_texture_pending(light.texture_rid))
        session_unsupported("canvas_light_set_texture", UnsupportedReason::CanvasLightTexture);
      bool finite = true;
      for (float value : light.entry.floats) finite = finite && std::isfinite(value);
      if (!finite && !light_nonfinite_logged_) {
        log_line("canvas light: nonfinite float");
        light_nonfinite_logged_ = true;
      }
      light_texture_ref(light, finite ? texture : 0);
      if (light.entry.texture == 0) {
        if (light.enabled && finite && light.texture_rid && light_texture_pending(light.texture_rid)) {
          const auto pending = once ? map_texture_id(light.texture_rid, true) : 0;
          if (pending) {
            auto row = light.entry;
            row.texture = pending;
            row.order = static_cast<std::uint32_t>(out.lights.size());
            once->once_pending_lights.push_back(std::move(row));
          } else if (incomplete) {
            incomplete->canvases.insert(canvas);
          }
        }
        continue;
      }
      light_reports(light);
      light.entry.order = static_cast<std::uint32_t>(out.lights.size());
      if (!listed.contains(canvas)) listed.emplace(canvas, light.entry.order);
      out.lights.push_back(light.entry);
    }
  }
  for (const auto &viewport : light_viewport_canvases_) {
    std::optional<std::uint32_t> last;
    for (std::uint32_t canvas : viewport.second) {
      const auto at = listed.find(canvas);
      if (at == listed.end()) continue;
      if (last && *last > at->second)
        session_unsupported("viewport_attach_canvas", UnsupportedReason::CanvasLightOrder);
      last = at->second;
    }
  }
  // The ID table is canonical by id; order holds the engine's light walk.
  std::sort(out.lights.begin(), out.lights.end(), [](const auto &a, const auto &b) {
    return a.id < b.id;
  });
}

}  // namespace rs
}  // namespace grc
