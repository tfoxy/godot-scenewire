#include "rs_platform.h"
#include "rs_dev_paths.h"
#include "rs_adopt.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <chrono>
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

#ifdef GRC_ADOPT_TEST
// Exercise storage resolution and staging together without an attached engine.
bool adopt_test_readback_requires_2d();
bool adopt_test_canvas_texture_resolve(std::uint64_t rid, CanvasTextureChannels *out);
void adopt_test_canvas_texture_forget(std::uint64_t rid);
#endif

namespace {
// Texture lookup timing is shared with lazy adoption; use the arm clock only while profiling.
std::uint64_t arm_or_now_ns() { return g_arm_profile ? g_arm_clock() : now_ns(); }

void record_refusal_locked(RefusalRecord record) {
  if (g_refusal_records.size() < kRefusalRecordCap)
    g_refusal_records.push_back(std::move(record));
  else ++g_refusal_records_dropped;
}

bool refused_locked(std::uint64_t rid) { return g_refused.find(rid) != g_refused.end(); }

// True when `rid` was not refused before (the caller counts it once).
bool refuse_locked(std::uint64_t rid, Refusal why) {
  if (refused_locked(rid)) {
    return false;
  }
  g_refused[rid] = why;
  if (why == Refusal::Texture) g_refused_textures.fetch_add(1, std::memory_order_release);
  return true;
}
}  // namespace

namespace rs_adopt_impl {
bool is_refused(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return refused_locked(rid);
}

bool refuse(std::uint64_t rid, Refusal why) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return refuse_locked(rid, why);
}

bool gl_texture_readback() {
#ifdef GRC_ADOPT_TEST
  return adopt_test_readback_requires_2d();
#else
  return !g_res_dummy_host.load(std::memory_order_relaxed) &&
         canvas_texture_readback_requires_2d();
#endif
}

TextureProof texture_resource_proof(void *object, std::uint64_t rid) {
  if (!object || !gl_texture_readback()) return TextureProof::Unknown;
  static void *texture_2d = Tags::tag("Texture2D");
  static void *layered = Tags::tag("TextureLayered");
  static void *texture_3d = Tags::tag("Texture3D");
  static void *canvas = Tags::tag("CanvasTexture");
  if (as(object, canvas)) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_canvas_resource_rids.insert(rid);
    return TextureProof::Disproven;
  }
  if (as(object, layered) || as(object, texture_3d)) return TextureProof::Disproven;
  return as(object, texture_2d) ? TextureProof::Proven : TextureProof::Unknown;
}
}  // namespace rs_adopt_impl

namespace {
// D7's page test, without touching the page: the dummy's creation copy `c` is a page state the
// current page `i` grew from (glyphs are only ever added to a shelf atlas), so every non-zero byte
// of `c` equals `i`'s and `c` is not blank. Only a page that passes is confirmed by RID.
bool page_consistent(const ImageShape &c, const ImageShape &i) {
  if (c.width != i.width || c.height != i.height || c.format != i.format ||
      c.mipmaps != i.mipmaps || c.data == nullptr || i.data == nullptr || c.level0_bytes <= 0 ||
      c.level0_bytes != i.level0_bytes) {
    return false;
  }
  bool any = false;
  for (std::int64_t k = 0; k < c.level0_bytes; ++k) {
    if (c.data[k] != 0) {
      any = true;
      if (c.data[k] != i.data[k]) {
        return false;
      }
    }
  }
  return any;
}

// The page `rid` is, confirmed through the TextServer (font_get_glyph_texture_rid of a glyph on
// it), or false. `creation` is the dummy's copy; `*current` receives the page's current image.
bool find_atlas_page(void *ts, std::uint64_t rid, const ImageShape &creation, RefSlot *current) {
  revalidate_census_fonts();
  for (const FontPage &fp : g_census.pages) {
    RefSlot page_image;
    const GDExtensionConstTypePtr a3[3] = {&fp.font, fp.size, &fp.page};
    ptrcall(kTsFontGetTextureImage, ts, a3, &page_image.slot);
    if (!page_consistent(creation, shape_of(page_image.object()))) {
      continue;
    }
    // A glyph on that page (font_get_glyph_list is the cache's glyph map).
    Builtin glyphs(GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY);
    const GDExtensionConstTypePtr a2[2] = {&fp.font, fp.size};
    ptrcall(kTsFontGetGlyphList, ts, a2, glyphs.ptr());
    const std::int32_t *cow = nullptr;
    std::memcpy(&cow, glyphs.data + 8, sizeof(cow));
    const std::int64_t count = cowdata_size(cow);
    for (std::int64_t g = 0; g < count; ++g) {
      const std::int64_t glyph = cow[g];
      const GDExtensionConstTypePtr ag[3] = {&fp.font, fp.size, &glyph};
      std::int64_t idx = -1;
      ptrcall(kTsFontGetGlyphTextureIdx, ts, ag, &idx);
      if (idx != fp.page) {
        continue;
      }
      std::uint64_t page_rid = 0;
      ptrcall(kTsFontGetGlyphTextureRid, ts, ag, &page_rid);
      if (page_rid != rid) {
        break;  // this page is another texture; keep looking
      }
      ptrcall(kTsFontGetTextureImage, ts, a3, &current->slot);
      return current->object() != nullptr;
    }
  }
  return false;
}

rs2::AdoptedContent declared(rs2::AdoptedContent honest) {
  return fault() == AdoptFault::ClaimCurrent ? rs2::AdoptedContent::Current : honest;
}

// LAR1: a CanvasTexture's channels are the registry's (rs_registry.h RegistryCanvasTexture), not
// a map of this file's: LATE-SPINE's g_ctex_channels moved there, recorded with GRC_ADOPT=arm only
// and armed or not.

// canvas2d: the resource's specular colour and shininess. Bound on first use, so that without the
// switch adoption needs no bind it did not need before. False: a getter is not there.
bool canvas_resource_shading(void *canvas, rs::CanvasShading *out) {
  const auto color_bind = method_bind("CanvasTexture", "get_specular_color", 3444240500LL);
  const auto shininess_bind = method_bind("CanvasTexture", "get_specular_shininess", 1740695150LL);
  if (color_bind == nullptr || shininess_bind == nullptr) return false;
  float color[4] = {0.0f, 0.0f, 0.0f, 0.0f};  // a Color is four floats in every build
  double shininess = 0.0;                     // ptrcall carries a float as a double
  g_iface.object_method_bind_ptrcall(color_bind, canvas, nullptr, color);
  g_iface.object_method_bind_ptrcall(shininess_bind, canvas, nullptr, &shininess);
  out->color = {color[0], color[1], color[2], color[3]};
  out->shininess = static_cast<float>(shininess);
  return true;
}

// PM9: read a cached CanvasTexture resource's channels and register the adopted entry, as
// canvas_texture_create + set_channel + set_filter + set_repeat would have (the residual path,
// adopt_canvas_texture_locked_out). `canvas` is the CanvasTexture resource object.
bool adopt_canvas_texture_resource(void *canvas, std::uint64_t rid) {
  std::uint64_t diffuse = 0;
  std::uint64_t normal = 0;
  std::uint64_t specular = 0;
  rs::CanvasShading shading;
  if (mirror_instance().canvas2d() && !canvas_resource_shading(canvas, &shading)) {
    return false;  // canvas2d assumes no value: adoption's refusal
  }
  TextureProof diffuse_2d = TextureProof::Unknown, normal_2d = TextureProof::Unknown,
      specular_2d = TextureProof::Unknown;
  {
    RefSlot slot;
    ptrcall(kCtexGetDiffuseTexture, canvas, nullptr, &slot.slot);
    if (slot.object() != nullptr) {
      diffuse = get_rid(kResourceGetRid, slot.object());
      diffuse_2d = texture_resource_proof(slot.object(), diffuse);
    }
  }
  {
    RefSlot slot;
    ptrcall(kCtexGetNormalTexture, canvas, nullptr, &slot.slot);
    if (slot.object() != nullptr) {
      normal = get_rid(kResourceGetRid, slot.object());
      normal_2d = texture_resource_proof(slot.object(), normal);
    }
  }
  {
    RefSlot slot;
    ptrcall(kCtexGetSpecularTexture, canvas, nullptr, &slot.slot);
    if (slot.object() != nullptr) {
      specular = get_rid(kResourceGetRid, slot.object());
      specular_2d = texture_resource_proof(slot.object(), specular);
    }
  }
  std::int64_t filter = 0;
  std::int64_t repeat = 0;
  ptrcall(kCtexGetTextureFilter, canvas, nullptr, &filter);
  ptrcall(kCtexGetTextureRepeat, canvas, nullptr, &repeat);
  // The channel textures are adopted first (a canvas texture's diffuse must be a known texture);
  // one the mirror knows or this stream refused is not read back again (CanvasTextures share
  // atlas pages).
  materialize_texture(diffuse, diffuse_2d);
  materialize_texture(normal, normal_2d);
  materialize_texture(specular, specular_2d);
  if (stage_pending(diffuse) || stage_pending(normal) || stage_pending(specular)) {
    stage_queue(rid);
    return false;
  }
  return hooks_adopt_canvas_texture(rid, diffuse, normal, specular, static_cast<std::int32_t>(filter),
                                    static_cast<std::int32_t>(repeat), shading);
}

// PM9 (late-arm canvas texture adoption), the residual path only since LAR1 (design Q3): a
// CanvasTexture the registry never saw created (it predates the extension's load) whose channels
// are read from its resource, found in the resource cache by the census. The channel textures are
// adopted through G8r first, then the canvas texture entry is registered.
bool adopt_canvas_texture_locked_out(std::uint64_t rid) {
  std::string path;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    const auto it = g_census.canvas_textures.find(rid);
    if (it == g_census.canvas_textures.end()) {
      return false;
    }
    path = it->second;
  }
  void *loader = singleton_object("ResourceLoader");
  if (loader == nullptr) {
    return false;
  }
  RefSlot res;
  {
    OwnedString arg(path);
    const GDExtensionConstTypePtr args[1] = {arg.data};
    cached_ref(loader, args, &res.slot);
  }
  void *canvas = res.object();
  void *ct_tag = Tags::tag("CanvasTexture");
  // As the node path: the cached resource at the census path must still be this CanvasTexture
  // (the path may have been re-cached by another resource since the census).
  if (canvas == nullptr || ct_tag == nullptr || as(canvas, ct_tag) == nullptr ||
      get_rid(kResourceGetRid, canvas) != rid) {
    return false;
  }
  return adopt_canvas_texture_resource(canvas, rid);
}

// Renderer storage is consulted only for a first reference to an unknown RID. The resolver
// caches bindings until the next arm or detach; channel images follow the normal adoption path.
bool adopt_canvas_texture_resolved(std::uint64_t rid) {
  // The storage layout holds no specular colour or shininess, so canvas2d cannot use this path.
  if (mirror_instance().canvas2d()) return false;
  CanvasTextureChannels c;
#ifdef GRC_ADOPT_TEST
  if (!adopt_test_canvas_texture_resolve(rid, &c)) return false;
#else
  if (!canvas_texture_resolve(rid, &c)) return false;
#endif
  materialize_texture(c.diffuse);
  materialize_texture(c.normal);
  materialize_texture(c.specular);
  // A pending channel is a dependency, not a refusal. Retry the wrapper through the same
  // frame drain so its original draw can recover after all channel textures are known.
  if (stage_pending(c.diffuse) || stage_pending(c.normal) || stage_pending(c.specular)) {
    // Setters cannot update a wrapper until it is known. Re-read storage on the retry so a
    // channel or sampling change during these frame drains survives adoption.
#ifdef GRC_ADOPT_TEST
    adopt_test_canvas_texture_forget(rid);
#else
    canvas_texture_resolver_forget(rid);
#endif
    stage_queue(rid);
    return false;
  }
  if (!mirror_instance().knows_texture(c.diffuse) || is_refused(c.diffuse)) return false;
  return hooks_adopt_canvas_texture(rid, c.diffuse, c.normal, c.specular, c.filter, c.repeat);
}

// LAR1 (design R4, M8 generalized): a registered CanvasTexture -- one whose canvas_texture_create
// the hooks saw, before or after the arm -- adopted from the registry's recorded channels, filter
// and repeat, its channel textures first. No getter runs on the CanvasTexture RID itself (it has
// none, and the kind is the registry's, not inferred from texture_2d_get's empty answer). Refused,
// typed `canvas-empty`, when no diffuse was ever set: a CanvasTexture with no diffuse has nothing
// to draw from, so there is nothing to adopt. Main thread (the channel read-backs).
void adopt_canvas_texture_registered(std::uint64_t rid, const rs::RegistryCanvasTexture &c) {
  auto record = refusal_record(rid, "canvas-empty");
  const std::uint64_t t0 = now_ns();
  bool adopted = false;
  if (c.diffuse_set && c.diffuse != 0) {
    materialize_texture(c.diffuse);
    materialize_texture(c.normal);
    materialize_texture(c.specular);
    if (stage_pending(c.diffuse) || stage_pending(c.normal) || stage_pending(c.specular)) {
      stage_queue(rid);
      return;
    }
    adopted = hooks_adopt_canvas_texture(rid, c.diffuse, c.normal, c.specular, c.filter, c.repeat,
                                         {c.base_color, c.shininess});
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (adopted) {
    ++g_res_stats.textures;
    ++g_res_stats.textures_canvas;
    ++g_res_stats.canvas_registry;
  } else if (refuse_locked(rid, Refusal::Texture)) {
    ++g_res_stats.textures_refused;
    record_refusal_locked(std::move(record));
    if (!c.diffuse_set || c.diffuse == 0) {
      ++g_res_stats.refused_canvas_empty;
    }
  }
  g_res_stats.lookup_ns += now_ns() - t0;
}

const BindSpec kReloadBinds[kReloadBindCount] = {
    {"ResourceLoader", "load", 3358495409LL},
    {"CompressedTexture2D", "get_load_path", 201670096LL},
    {"Texture2D", "get_width", 3905245786LL},
    {"Texture2D", "get_height", 3905245786LL},
    {"Image", "set_data", 2740482212LL},
    {"Image", "get_data_size", 3905245786LL},
};

GDExtensionPtrConstructor g_reload_bytes_new = nullptr;
}  // namespace

namespace rs_adopt_impl {
bool reload_binds_ready() {
  if (!adopt_binds_ready(nullptr)) return false;
  for (int i = 0; i < kReloadBindCount; ++i) {
    if (i == kReloadDataSize && g_iface.image_get_data) continue;
    // The same (String, String, CacheMode) -> Resource, bound at another hash; 4.5.1 lists it as compatible.
    const std::int64_t hash = i == kReloadLoad && engine_profile().legacy_scene_api
                                  ? 2622212233LL : kReloadBinds[i].hash;
    if (!g_reload_bind[i]) g_reload_bind[i] = method_bind(
        kReloadBinds[i].cls, kReloadBinds[i].method, hash);
  }
  g_reload_bytes_new = g_iface.variant_get_ptr_constructor(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY, 0);
  StringName resize("resize");
  g_reload_bytes_resize = g_iface.variant_get_ptr_builtin_method(
      GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY, resize.ptr(), 848867239LL);
  if (g_iface.get_proc_address) g_reload_bytes_index =
      reinterpret_cast<GDExtensionInterfacePackedByteArrayOperatorIndex>(
          g_iface.get_proc_address("packed_byte_array_operator_index"));
  for (int i = 0; i < kReloadBindCount; ++i)
    if (!g_reload_bind[i] && !(i == kReloadDataSize && g_iface.image_get_data)) return false;
  return g_reload_bytes_new && g_reload_bytes_resize && g_reload_bytes_index;
}

void reload_refuse(ReloadEntry entry, ReloadRefusal code, const std::string &why) {
  auto record = refusal_record(entry.rid, reload_refusal_name(code));
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (!refuse_locked(entry.rid, Refusal::Texture)) return;
  record_refusal_locked(std::move(record));
  ++g_res_stats.textures_refused;
  auto &r = g_reload_stats.refused;
  switch (code) {
    case ReloadRefusal::UnsafeEdited: ++r.reload_unsafe; break;
    case ReloadRefusal::NoPath: ++r.released_no_path; break;
    case ReloadRefusal::Mismatch: ++r.reload_mismatch; break;
    case ReloadRefusal::Failed: ++r.reload_failed; break;
    case ReloadRefusal::EvictedUnverifiable: ++r.evicted_unverifiable; break;
    case ReloadRefusal::EvictedMidArm: ++r.evicted_mid_arm; break;
  }
  entry.code = code;
  entry.why = why;
  if (g_reload_entries.size() < kReloadEntryCap) g_reload_entries.push_back(std::move(entry));
  else ++g_reload_entries_dropped;
}

// The temporary resource dies while its RID is still suppressed; its Image survives the scope.
void reload_one(ReloadEntry entry, const void *path, bool check_mipmaps, bool check_format) {
  if (!hooks_reload_scope_begin()) {
    {
      std::lock_guard<std::mutex> lock(g_res_mutex);
      ++g_reload_stats.scope_anomalies;
    }
    reload_refuse(std::move(entry), ReloadRefusal::UnsafeEdited, "nested");
    return;
  }
  auto image = std::make_unique<RefSlot>();
  bool loaded_resource = false;
  std::uint64_t temp = 0;
  {
    RefSlot res;
    OwnedString hint("");
    const std::int64_t cache_mode = 0;
    const GDExtensionConstTypePtr args[] = {path, hint.data, &cache_mode};
    void *loader = singleton_object("ResourceLoader");
    if (loader) g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadLoad], loader, args, &res.slot);
    loaded_resource = res.object() != nullptr;
    if (loaded_resource) temp = get_rid(kResourceGetRid, res.object());
    void *server = singleton_object("RenderingServer");
    if (temp && server) {
      const GDExtensionConstTypePtr image_args[] = {&temp};
      ptrcall(kRsTexture2dGet, server, image_args, &image->slot);
    }
  }
  ReloadScopeCounts counts;
  hooks_reload_scope_end(&counts);
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    if (counts.frees != counts.creates) ++g_reload_stats.temp_outlived;
  }
  if (!loaded_resource || !temp || !image->object()) {
    reload_refuse(std::move(entry), ReloadRefusal::Failed,
                  !loaded_resource ? "load-null" : !temp ? "no-rid" : "no-image");
    return;
  }
  if (counts.creates != 1 || counts.extra != 0) {
    {
      std::lock_guard<std::mutex> lock(g_res_mutex);
      ++g_reload_stats.scope_anomalies;
    }
    const auto why = "scope-creates=" + std::to_string(counts.creates);
    reload_refuse(std::move(entry), ReloadRefusal::UnsafeEdited, why);
    return;
  }
  entry.loaded = reload_shape(shape_of(image->object()));
  const bool skip_verify = fault() == AdoptFault::ReloadSkipVerify;
  if (skip_verify) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    ++g_reload_stats.verify_skipped;
  } else if (!reload_verify(*entry.loaded, entry.record, check_mipmaps, check_format)) {
    reload_refuse(std::move(entry), ReloadRefusal::Mismatch, {});
    return;
  }
  const auto &shape = *entry.loaded;
  auto bytes = expected_data_bytes(shape.format, shape.width, shape.height, shape.mipmaps);
  if (bytes < 0) bytes = vram_data_bytes(shape.format, shape.width, shape.height, shape.mipmaps);
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (entry.cause == ReloadCause::Residual) {
    ++g_reload_stats.candidates.residual_formats[image_format_name(shape.format)];
    entry.record.format = shape.format;
    entry.record.mipmaps = shape.mipmaps;
  }
  g_reload_sources[entry.rid] = std::move(image);
  if (bytes > 0) g_reload_stats.held_bytes += bytes;
  ++g_reload_stats.reloaded;
  if (g_reload_entries.size() < kReloadEntryCap) g_reload_entries.push_back(std::move(entry));
  else ++g_reload_entries_dropped;
}
}  // namespace rs_adopt_impl

namespace {
// The texture family's read-back for a RID the registry does not hold as a CanvasTexture: a
// registered 2D texture (its getter is the payload) or any unregistered RID (the residual path,
// design Q3). LAR6 (design R4, Q4 M3): a registered texture whose `updated` bit is clear was never
// changed since its create, so the getter's creation copy IS its content: `current`, provably,
// with no census and no TextServer read. Anything updated (an ImageTexture.update, a glyph page
// growing, a texture_replace) keeps G8r's rule: an atlas page or a cached compressed texture is
// current, anything else creation. Rendered attach slices the census before dependent textures
// drain; direct callers retain lazy one-shot construction when such a texture needs it.
// GL, main thread: the drawing node's `texture` property is the Resource the draw names when it
// is a Resource whose RID is exactly `rid`; its class then proves 2D (Texture2D, and neither
// layered, 3D nor a CanvasTexture wrapper). No node, no property, another RID or another class
// proves nothing. One lookup per unproven RID: the guard refuses (or adopts) it right after.
bool node_texture_proves_2d(std::uint64_t rid) {
  const std::vector<std::uint64_t> items = take_draw_items(rid);
  if (items.empty()) return false;
  static GDExtensionMethodBindPtr get = method_bind("Object", "get", 2760726917LL);
  static void *resource = Tags::tag("Resource");
  static void *texture_2d = Tags::tag("Texture2D");
  static void *layered = Tags::tag("TextureLayered");
  static void *texture_3d = Tags::tag("Texture3D");
  static void *canvas = Tags::tag("CanvasTexture");
  if (get == nullptr || resource == nullptr || texture_2d == nullptr) return false;
  for (const std::uint64_t item : items) {
    void *node = node_of(item);
    if (node == nullptr) continue;
    StringName key("texture");
    const GDExtensionConstTypePtr args[1] = {key.ptr()};
    VariantSlot value;
    g_iface.object_method_bind_ptrcall(get, node, args, value.data);
    if (value.type() != GDEXTENSION_VARIANT_TYPE_OBJECT) continue;
    void *object = nullptr;
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT)(&object, value.data);
    if (object == nullptr || as(object, resource) == nullptr ||
        get_rid(kResourceGetRid, object) != rid) continue;
    if (as(object, texture_2d) != nullptr && !as(object, layered) && !as(object, texture_3d) &&
        !as(object, canvas))
      return true;
  }
  return false;
}

void adopt_texture_locked_out(std::uint64_t rid) {
  ArmPhase phase(&AdoptMaterialStats::arm_texture_other_ns);
  if (g_arm_profile) ++g_arm_profile->arm_texture_other;
  const std::uint64_t t0 = arm_or_now_ns();
  const bool main = std::this_thread::get_id() == g_res_main;
  rs::RegistryKind kind = rs::RegistryKind::Texture2d;
  bool updated = true;
  const bool registered_now = rs::registry_on() && rs::registry_lookup(rid, &kind, &updated);
  const bool pristine = registered_now &&
                        rs::registry_family(kind) == rs::RegistryFamily::Texture && !updated;
  std::optional<WarmEntry> warm;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    const auto it = g_warm.find(rid);
    if (it != g_warm.end()) {
      warm.emplace(std::move(it->second));
      g_warm.erase(it);
    }
  }
  if (warm) {
    RegistryHoldRef hold;
    const bool stale_hold = warm->source == WarmSource::Hold &&
        (!registry_hold(rid, &hold) || hold.rec.seq != warm->hold_seq);
    if (stale_hold || warm_stale(warm->updated_at_warm, registered_now, updated)) {
      {
        std::lock_guard<std::mutex> lock(g_res_mutex);
        ++g_warm_stats.discarded_stale;
        if (warm->source == WarmSource::Reload) ++g_reload_stats.dropped_stale;
      }
      if (warm->body.task && warm->body.task->claim.cancel()) {
        warm->body.task->drop_source();
        warm_counters().note_cancel(warm_now_ns());
      }
      warm.reset();  // Image references are released outside the capture lock.
    } else {
      const bool promoted = hooks_warm_promote(warm->body.task);
      const bool in_flight = warm->body.job && !warm->body.job->done();
      const auto content = rs2::AdoptedContent::Current;
      bool decoded = false;
      const bool adopted = !mirror_instance().knows_texture(rid) &&
          hooks_adopt_texture_warm(rid, std::move(warm->body), declared(content),
                                   warm_source_name(warm->source), &decoded);
      std::lock_guard<std::mutex> lock(g_res_mutex);
      if (promoted) ++g_warm_stats.promoted;
      if (adopted) {
        ++g_res_stats.textures;
        if (declared(content) == rs2::AdoptedContent::Current) ++g_res_stats.textures_current;
        else ++g_res_stats.textures_creation;
        if (warm->source == WarmSource::Cache) ++g_res_stats.compressed;
        if (warm->source == WarmSource::Registry) ++g_res_stats.textures_registry;
        if (warm->source == WarmSource::Hold) ++g_warm_stats.served_hold;
        if (decoded) ++g_res_stats.decoded;
        if (warm->source == WarmSource::Reload) {
          ++g_res_stats.textures_reload;
          ++g_reload_stats.adopted_from_reload;
          for (auto &entry : g_reload_entries) {
            if (entry.rid == rid && !entry.code) { entry.adopted = true; break; }
          }
          ++g_warm_stats.served_reload;
        }
        ++g_warm_stats.served;
        if (in_flight) ++g_warm_stats.served_in_flight;
        if (g_arm_profile) {
          --g_arm_profile->arm_texture_other;
          ++g_arm_profile->arm_texture_warm;
          // Charge the entire lookup/promotion/publication to the warm phase.
          g_arm_phase = &AdoptMaterialStats::arm_texture_warm_ns;
          if (in_flight) {
            ++g_arm_profile->arm_texture_in_flight;
            g_arm_profile->arm_texture_in_flight_ns += arm_or_now_ns() - t0;
          }
        }
      } else {
        ++g_warm_stats.discarded_superseded;
        if (warm->source == WarmSource::Reload) ++g_reload_stats.dropped_unreferenced;
      }
      g_res_stats.lookup_ns += arm_or_now_ns() - t0;
      return;
    }
  }
  // Warm hits retain their eager arm-time preparation and promotion. Only misses wait
  // for the attached frame callback, including the main-thread Image duplication.
  if (rid != g_stage_current && stage_queue(rid)) {
    if (g_arm_profile) {
      --g_arm_profile->arm_texture_other;
      ++g_arm_profile->arm_texture_queued;
      g_arm_phase = &AdoptMaterialStats::arm_texture_queued_ns;
    }
    return;
  }
  RegistryHoldRef hold;
  const bool held = registered_now && registry_hold(rid, &hold);
  {
    std::unique_lock<std::mutex> lock(g_res_mutex);
    if (main && !pristine && !held && !g_census.built) {
      if (g_census_wanted.load(std::memory_order_relaxed)) {
        // The current staged item stays pending while attach's census is unfinished.
        lock.unlock();
        if (!stage_queue(rid)) queue_offmain(rid, RefKind::Texture);
        return;
      }
      build_census();
    }
  }
  std::unique_ptr<RefSlot> reload_source;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    auto it = g_reload_sources.find(rid);
    if (it != g_reload_sources.end()) {
      reload_source = std::move(it->second);
      g_reload_sources.erase(it);
    }
  }
  RefSlot creation;
  bool compressed = false;
  const bool gl_readback = !held && !reload_source && gl_texture_readback();
  bool canvas_wrapper = false;
  if (!held && !reload_source) {
    if (gl_readback) {
      TextureProof proof = TextureProof::Unknown;
      {
        std::lock_guard<std::mutex> lock(g_res_mutex);
        if (!pristine) compressed = census_compressed_at_reference(rid);
        const auto it = g_texture_proofs.find(rid);
        if (it != g_texture_proofs.end()) proof = it->second;
        canvas_wrapper = g_canvas_resource_rids.count(rid) || g_census.canvas_textures.count(rid);
      }
      const bool kind_proves_2d = registered_now &&
          (kind == RegistryKind::Texture2d || kind == RegistryKind::TexturePlaceholder) &&
          !rs::registry_texture_storage_unproven(rid);
      bool proven = proof != TextureProof::Disproven &&
          (proof == TextureProof::Proven || compressed || kind_proves_2d);
      if (!proven && !canvas_wrapper && main && proof == TextureProof::Unknown &&
          node_texture_proves_2d(rid)) {
        remember_texture_proof(rid, TextureProof::Proven);
        std::lock_guard<std::mutex> lock(g_res_mutex);
        ++g_res_stats.node_proven;
        proven = true;
      }
      if (proven || canvas_wrapper) take_draw_items(rid);
      if (!proven && !canvas_wrapper) {
        auto record = refusal_record(rid, "not-2d-unproven");
        std::lock_guard<std::mutex> lock(g_res_mutex);
        if (refuse_locked(rid, Refusal::Texture)) {
          ++g_res_stats.textures_refused;
          ++g_res_stats.refused_not_2d_unproven;
          record_refusal_locked(std::move(record));
        }
        g_res_stats.lookup_ns += arm_or_now_ns() - t0;
        return;
      }
    }
    void *rs_singleton = singleton_object("RenderingServer");
    if (rs_singleton != nullptr && !canvas_wrapper) {
      const GDExtensionConstTypePtr args[1] = {&rid};
      // RenderingDevice::texture_get_data_async requires the render thread (Godot 4.5
      // ERR_RENDER_THREAD_GUARD). This attached callback runs on the main thread and
      // capture has no calibrated render-thread submission/callback lifetime path.
      // Keep the synchronous getter here, inside the per-frame adoption budget.
#if defined(GRC_GL_READBACK_PROBE) && SCENEWIRE_DEV_PATHS
      // Probe builds intercept the hazardous RID before entering the engine getter.
      const char *probe_rid = rs::env("GRC_TEST_NON2D_RID");
      if (probe_rid && std::strtoull(probe_rid, nullptr, 10) == rid) {
        const char *allow_rd = rs::env("GRC_TEST_ALLOW_RD_READBACK");
        const bool skip = !allow_rd || std::strcmp(allow_rd, "1") != 0;
        std::fprintf(stderr, "GRC_GL_READBACK_PROBE attempted rid=%llu layers=3 skipped=%d\n",
                     static_cast<unsigned long long>(rid), skip ? 1 : 0);
        if (!skip) ptrcall(kRsTexture2dGet, rs_singleton, args, &creation.slot);
      } else
#endif
      ptrcall(kRsTexture2dGet, rs_singleton, args, &creation.slot);
    }
  }
  void *creation_image = held ? const_cast<void *>(hold.image.get()) :
      reload_source ? reload_source->object() : creation.object();
  if (creation_image == nullptr) {
    // A pre-load CanvasTexture has no image getter. Try the cached Resource census, then the
    // opt-in exact-build storage resolver. Unvalidated layouts, placeholders and unresolved
    // channel bindings retain the existing no-image refusal.
    auto record = refusal_record(rid, "no-image");
    const bool adopted_canvas = main &&
        (adopt_canvas_texture_locked_out(rid) || adopt_canvas_texture_resolved(rid));
    if (stage_pending(rid)) return;
    std::lock_guard<std::mutex> lock(g_res_mutex);
    if (adopted_canvas) {
      ++g_res_stats.textures;
      ++g_res_stats.textures_canvas;
      ++g_res_stats.canvas_residual;
    } else if (refuse_locked(rid, Refusal::Texture)) {
      ++g_res_stats.textures_refused;
      ++g_res_stats.refused_no_image;
      record_refusal_locked(std::move(record));
    }
    g_res_stats.lookup_ns += arm_or_now_ns() - t0;
    return;
  }
  if (!held && !reload_source && g_stage_current == rid) {
    const auto shape = shape_of(creation_image);
    auto bytes = expected_data_bytes(shape.format, shape.width, shape.height, shape.mipmaps);
    if (bytes < 0) bytes = vram_data_bytes(shape.format, shape.width, shape.height, shape.mipmaps);
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    if (bytes > 0) g_stage_stats.readback_bytes += bytes;
  }
  if (!held && !reload_source && fault() != AdoptFault::ReloadOff) {
    RegistryTextureRecord record;
    const bool registered = registry_texture(rid, &record);
    const Shape shape = reload_shape(shape_of(creation_image));
    const bool evicted = registered && record.facts.known && evicted_signature(shape, record.facts);
    const bool unverifiable = g_res_dummy_host.load(std::memory_order_relaxed) &&
                              !registry_lookup(rid, nullptr) && shape.width == 1 &&
                              shape.height == 1 && shape.format == 0 && !shape.mipmaps;
    if (evicted || unverifiable) {
      ReloadEntry entry;
      entry.rid = rid;
      entry.cause = evicted ? ReloadCause::Evicted : ReloadCause::Residual;
      entry.record = {record.facts.width, record.facts.height, record.facts.format, record.facts.mipmaps};
      entry.loaded = shape;
      reload_refuse(std::move(entry), evicted ? ReloadRefusal::EvictedMidArm :
                                             ReloadRefusal::EvictedUnverifiable, {});
      return;
    }
  }
  if (!held && !reload_source && !pristine && !gl_readback) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    compressed = census_compressed_at_reference(rid);
  }
  void *image = creation_image;
  rs2::AdoptedContent content = rs2::AdoptedContent::Creation;
  const char *source = "dummy";
  bool atlas = false;
  RefSlot current;
  if (held) {
    content = rs2::AdoptedContent::Current;
    source = "hold";
  } else if (reload_source) {
    content = rs2::AdoptedContent::Current;
    source = "reload";
  } else if (pristine) {
    content = rs2::AdoptedContent::Current;  // LAR6: never updated, so the creation copy is current
    source = "registry";
  } else if (compressed) {
    content = rs2::AdoptedContent::Current;  // never updated in place (D6)
    source = "cache";
  } else if (main) {
    RefSlot ts_holder;
    void *ts = text_server(&ts_holder);
    if (ts != nullptr && find_atlas_page(ts, rid, shape_of(creation_image), &current)) {
      atlas = true;
      content = rs2::AdoptedContent::Current;
      if (fault() == AdoptFault::AtlasFromDummy) {
        source = "dummy";  // the fault: the stale copy, still declared current
      } else {
        image = current.object();
        source = "textserver";
      }
    }
  }
  bool decoded = false;
  bool adopted = false;
  // The page test may have flushed a dirty page through the hooked update, which adopted it.
  if (!mirror_instance().knows_texture(rid)) {
    adopted = hooks_adopt_texture(rid, image, declared(content), source, &decoded);
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (adopted) {
    if (warm_eligible_at_reference(reload_source != nullptr, pristine, compressed,
        g_warm_census_at_warm && (registered_now || g_census.built_this_arm), held)) {
      ++g_warm_stats.decode_at_reference;
      if (g_warm_stats.decode_at_reference_rids.size() < 32)
        g_warm_stats.decode_at_reference_rids.push_back(rid);
    } else if (registered_now) ++g_warm_stats.lazy_at_reference.updated;
    else ++g_warm_stats.lazy_at_reference.unregistered;
    ++g_res_stats.textures;
    if (declared(content) == rs2::AdoptedContent::Current) {
      ++g_res_stats.textures_current;
    } else {
      ++g_res_stats.textures_creation;
    }
    if (atlas) ++g_res_stats.atlas_pages;
    if (compressed) ++g_res_stats.compressed;
    if (reload_source) {
      ++g_res_stats.textures_reload;
      ++g_reload_stats.adopted_from_reload;
      for (auto &entry : g_reload_entries) {
        if (entry.rid == rid && !entry.code) { entry.adopted = true; break; }
      }
    } else if (pristine) ++g_res_stats.textures_registry;
    if (held) ++g_warm_stats.lazy_from_hold;
    if (decoded) ++g_res_stats.decoded;
  } else if (reload_source) {
    ++g_reload_stats.dropped_unreferenced;
  }
  g_res_stats.lookup_ns += arm_or_now_ns() - t0;
}

// VS2 (Q3b(4)): a registered TextureProxy is never read back (texture_2d_get on a proxy returns its
// target's image, or nothing on the dummy); it is adopted by resolution, as texture_proxy_create
// resolves it: the recorded (adjacency) viewport, else the base (adopted first when it is a plain
// texture), else unresolved for the node route. The registry records the kind only when viewports
// are live, so this never runs otherwise.
void adopt_proxy_registered(std::uint64_t rid, const rs::RegistryProxy &proxy, TextureProof proof) {
  const std::uint64_t t0 = now_ns();
  const std::uint64_t frame = hooks_current_frame();
  std::uint64_t rt_viewport = 0;
  if (proxy.viewport != 0) {
    hooks_adopt_proxy(rid, 0, proxy.viewport, frame);
  } else if (proxy.base != 0 && render_target_viewport(proxy.base, &rt_viewport)) {
    // A rendered host's scene ViewportTexture re-pointed to a render target (D7 "by base RID"):
    // bound to that viewport, never read back.
    hooks_adopt_proxy(rid, 0, rt_viewport, frame);
  } else if (proxy.base != 0) {
    // A base naming a render target (rendered host) or another proxy is resolved by the mirror
    // (rt -> its viewport; proxy-of-proxy -> unresolved); only a plain texture is adopted first.
    rs::RegistryProxy nested;
    rs::RegistryKind base_kind = rs::RegistryKind::Texture2d;
    if (rs::registry_lookup(proxy.base, &base_kind) &&
        base_kind == rs::RegistryKind::TexturePlaceholder) {
      // A placeholder has no image to read back (texture_2d_get refuses it `no-image`): adopted as
      // what it is. AnimatedTexture's proxy names one on every headless host (its re-point runs
      // only in frame_pre_draw, which the dummy never emits).
      hooks_adopt_placeholder(proxy.base, frame);
    } else if (!rs::registry_is_viewport(proxy.base) && !rs::registry_proxy(proxy.base, &nested)) {
      materialize_texture(proxy.base, proof);
    }
    if (stage_pending(proxy.base)) {
      stage_queue(rid);
      return;
    }
    hooks_adopt_proxy(rid, proxy.base, 0, frame);
  } else {
    hooks_adopt_proxy(rid, 0, 0, frame);
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  ++g_res_stats.proxies;
  if (proxy.viewport != 0) ++g_res_stats.proxies_viewport;
  else if (rt_viewport != 0) ++g_res_stats.proxies_render_target;
  else if (proxy.base != 0) ++g_res_stats.proxies_base;
  else ++g_res_stats.proxies_unbased;
  g_res_stats.lookup_ns += now_ns() - t0;
}

// VS2 (Q3b(4)): a viewport's render-target texture drawn directly (a RegistryKind::Viewport RID
// the mirror does not map) is never read back: refused, typed `viewport`, once per stream.
void refuse_viewport_texture(std::uint64_t rid) {
  auto record = refusal_record(rid, "viewport");
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (refuse_locked(rid, Refusal::Texture)) {
    ++g_res_stats.textures_refused;
    ++g_res_stats.refused_viewport;
    record_refusal_locked(std::move(record));
  }
}
}  // namespace

namespace rs_adopt_impl {
void materialize_texture(std::uint64_t rid, TextureProof proof) {
  if (rid == 0 || mirror_instance().knows_texture(rid) || is_refused(rid)) {
    return;
  }
  if (gl_texture_readback()) remember_texture_proof(rid, proof);
  if (rs::registry_on()) {
    rs::RegistryProxy proxy;
    if (rs::registry_proxy(rid, &proxy)) {
      if (proof == TextureProof::Unknown && gl_texture_readback()) {
        std::lock_guard<std::mutex> lock(g_res_mutex);
        const auto it = g_texture_proofs.find(rid);
        if (it != g_texture_proofs.end()) proof = it->second;
      }
      adopt_proxy_registered(rid, proxy, proof);
      return;
    }
    // A viewport RID, or a rendered host's render-target texture (texture_2d_get on it would read
    // the render target back, D7): never read back.
    if (rs::registry_is_viewport(rid) || render_target_viewport(rid, nullptr)) {
      refuse_viewport_texture(rid);
      return;
    }
  }
  rs::RegistryCanvasTexture canvas;
  if (rs::registry_on() && rs::registry_canvas_texture(rid, &canvas)) {
    adopt_canvas_texture_registered(rid, canvas);
    return;
  }
  adopt_texture_locked_out(rid);
}

// mesh_get_surface's Dictionary value under `key`, into `out` (a Variant slot).
void dict_get(void *dict, const char *key, VariantSlot *out) {
  static GDExtensionPtrBuiltInMethod get = nullptr;
  if (get == nullptr) {
    StringName name("get");
    get = g_iface.variant_get_ptr_builtin_method(GDEXTENSION_VARIANT_TYPE_DICTIONARY, name.ptr(),
                                                  2205440559LL);
  }
  if (get == nullptr) {
    return;
  }
  OwnedString key_string(key);
  VariantSlot key_variant;
  g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING)(key_variant.data,
                                                                             key_string.data);
  VariantSlot fallback;
  const GDExtensionConstTypePtr args[2] = {key_variant.data, fallback.data};
  get(dict, args, out->data, 2);
}
}  // namespace rs_adopt_impl

namespace {
// A PackedByteArray value copied out of the Dictionary (owned bytes).
std::vector<std::uint8_t> dict_bytes(void *dict, const char *key) {
  std::vector<std::uint8_t> out;
  VariantSlot v;
  dict_get(dict, key, &v);
  if (v.type() != GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY) {
    return out;
  }
  Builtin bytes(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
  g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY)(bytes.ptr(),
                                                                                    v.data);
  const std::uint8_t *cow = nullptr;
  std::memcpy(&cow, bytes.data + 8, sizeof(cow));
  const std::int64_t count = cowdata_size(cow);
  if (cow != nullptr && count > 0) {
    out.assign(cow, cow + count);
  }
  return out;
}

std::int64_t dict_int(void *dict, const char *key) {
  VariantSlot v;
  dict_get(dict, key, &v);
  std::int64_t out = 0;
  variant_as(&v, GDEXTENSION_VARIANT_TYPE_INT, &out);
  return out;
}
}  // namespace

namespace rs_adopt_impl {
void adopt_mesh_locked_out(std::uint64_t rid) {
  const std::uint64_t t0 = now_ns();
  void *rs_singleton = singleton_object("RenderingServer");
  if (rs_singleton == nullptr) {
    return;
  }
  const GDExtensionConstTypePtr a1[1] = {&rid};
  std::int64_t count = 0;
  ptrcall(kRsMeshGetSurfaceCount, rs_singleton, a1, &count);
  struct Owned {
    std::vector<std::uint8_t> vertex, attribute, skin, index;
  };
  std::vector<Owned> owned(static_cast<std::size_t>(count > 0 ? count : 0));
  std::vector<AdoptSurface> surfaces;
  for (std::int64_t i = 0; i < count; ++i) {
    Builtin dict(GDEXTENSION_VARIANT_TYPE_DICTIONARY);
    const GDExtensionConstTypePtr a2[2] = {&rid, &i};
    ptrcall(kRsMeshGetSurface, rs_singleton, a2, dict.ptr());
    Owned &o = owned[static_cast<std::size_t>(i)];
    AdoptSurface a;
    a.primitive = static_cast<std::int32_t>(dict_int(dict.ptr(), "primitive"));
    a.format = static_cast<std::uint64_t>(dict_int(dict.ptr(), "format"));
    a.vertex_count = static_cast<std::uint32_t>(dict_int(dict.ptr(), "vertex_count"));
    a.index_count = static_cast<std::uint32_t>(dict_int(dict.ptr(), "index_count"));
    o.vertex = dict_bytes(dict.ptr(), "vertex_data");
    o.attribute = dict_bytes(dict.ptr(), "attribute_data");
    o.skin = dict_bytes(dict.ptr(), "skin_data");
    o.index = dict_bytes(dict.ptr(), "index_data");
    {
      VariantSlot v;
      dict_get(dict.ptr(), "aabb", &v);
      variant_as(&v, GDEXTENSION_VARIANT_TYPE_AABB, &a.aabb);
    }
    {
      VariantSlot v;
      dict_get(dict.ptr(), "uv_scale", &v);
      variant_as(&v, GDEXTENSION_VARIANT_TYPE_VECTOR4, &a.uv_scale);
    }
    {
      VariantSlot v;
      dict_get(dict.ptr(), "blend_shapes", &v);
      a.blend_shape_bytes = v.type() != GDEXTENSION_VARIANT_TYPE_NIL ? 1 : 0;
    }
    a.vertex = o.vertex.data();
    a.vertex_bytes = o.vertex.size();
    a.attribute = o.attribute.data();
    a.attribute_bytes = o.attribute.size();
    a.skin = o.skin.data();
    a.skin_bytes = o.skin.size();
    a.index = o.index.data();
    a.index_bytes = o.index.size();
    surfaces.push_back(a);
  }
  float aabb[6] = {};
  ptrcall(kRsMeshGetCustomAabb, rs_singleton, a1, aabb);
  const bool adopted = hooks_adopt_mesh(rid, surfaces, aabb);
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (adopted) {
    ++g_res_stats.meshes;
    g_res_stats.mesh_surfaces += static_cast<std::uint32_t>(surfaces.size());
  } else if (refuse_locked(rid, Refusal::Mesh)) {
    ++g_res_stats.meshes_refused;  // never read back again this stream
  }
  g_res_stats.lookup_ns += now_ns() - t0;
}
}  // namespace rs_adopt_impl

// LAR2's sabotage only (registry-mm-stride): PM9's format guess from the buffer's per-instance
// stride ((3d ? 12 : 8) + 4 x colors + 4 x custom). The ambiguous strides prefer the 2D reading,
// and colors over custom, so 2d + custom (12) and 3d (12) read as 2d + colors, and 3d + one of
// them (16) as 2d + both. The honest adoption never guesses: the registry recorded the allocation.
bool stride_guess_sabotage(std::int32_t instances, std::size_t floats, std::int32_t *format,
                           bool *colors, bool *custom) {
  *format = 0;
  *colors = false;
  *custom = false;
  if (instances <= 0) {
    return true;
  }
  if (floats % static_cast<std::size_t>(instances) != 0) {
    return false;
  }
  switch (floats / static_cast<std::size_t>(instances)) {
  case 8:
    return true;
  case 12:
    *colors = true;
    return true;
  case 16:
    *colors = true;
    *custom = true;
    return true;
  case 20:
    *format = 1;
    *colors = true;
    *custom = true;
    return true;
  default:
    return false;
  }
}

// Why a multimesh adoption refused (AdoptResourceStats' typed counters).
enum class MultimeshRefusal { None, Preload, EditedDummy, Buffer };

// a multimesh is adopted from the registry's
// recorded allocation, mesh, visible count and custom AABB -- exact on every renderer, where the
// getters answer 0 / RID() / AABB() on the dummy -- with the buffer from multimesh_get_buffer
// (payload-sized, so never recorded). PM9's stride guess and its read of the drawing node's
// MultiMesh are gone:
//   - not registered (created before the hooks: a load-late arm, or GRC_ADOPT_FAULT=registry-off):
//     refused, typed `preload-multimesh` (F1: a guessed format is worse than a refusal);
//   - on the dummy host, edited per instance since its last buffer (`edited`): the dummy dropped
//     those setters, so the getter is stale; refused, typed (O3);
//   - a buffer of the allocation's size: adopted with it (GLES3 always, the dummy after a
//     set_buffer); an empty one on the dummy (never set): the allocation's zeros, which is what
//     the engine holds; any other size: refused, typed `buffer`.
void adopt_multimesh_locked_out(std::uint64_t rid) {
  const std::uint64_t t0 = now_ns();
  rs::RegistryMultimesh reg;
  MultimeshRefusal refusal = MultimeshRefusal::None;
  bool adopted = false;
  if (!registry_multimesh(rid, &reg)) {
    refusal = MultimeshRefusal::Preload;
  } else if (g_res_dummy_host.load(std::memory_order_relaxed) && reg.edited) {
    refusal = MultimeshRefusal::EditedDummy;
  } else {
    void *rs_singleton = singleton_object("RenderingServer");
    if (rs_singleton == nullptr) {
      return;
    }
    const GDExtensionConstTypePtr a1[1] = {&rid};
    Builtin buffer(GDEXTENSION_VARIANT_TYPE_PACKED_FLOAT32_ARRAY);
    ptrcall(kRsMultimeshGetBuffer, rs_singleton, a1, buffer.ptr());
    std::vector<float> floats;
    {
      const std::uint8_t *cow = nullptr;
      std::memcpy(&cow, buffer.data + 8, sizeof(cow));
      const std::int64_t count = cowdata_size(cow);
      if (cow != nullptr && count > 0) {
        const float *data = reinterpret_cast<const float *>(cow);
        floats.assign(data, data + count);
      }
    }
    const std::size_t expected =
        static_cast<std::size_t>(reg.instances) *
        static_cast<std::size_t>(rs::registry_multimesh_stride(reg.format, reg.colors, reg.custom));
    if (floats.empty() && expected > 0 && g_res_dummy_host.load(std::memory_order_relaxed)) {
      floats.assign(expected, 0.0f);  // the dummy keeps no buffer until a set_buffer
    }
    Mirror::MultimeshAdopt adopt;
    adopt.instances = reg.instances;
    adopt.format = reg.format;
    adopt.colors = reg.colors;
    adopt.custom = reg.custom;
    adopt.indirect = reg.indirect;
    if (!g_res_dummy_host.load(std::memory_order_relaxed)) {
      // Detached tracking retains allocation flags and mesh only. These getters recover edits
      // made while detached without retaining instance-sized state or touching the host buffer.
      std::int64_t visible = -1;
      ptrcall(kRsMultimeshGetVisibleInstances, rs_singleton, a1, &visible);
      reg.visible = static_cast<std::int32_t>(visible);
      if (g_bind[kRsMultimeshGetCustomAabb])
        ptrcall(kRsMultimeshGetCustomAabb, rs_singleton, a1, reg.custom_aabb.data());
    }
    adopt.visible = reg.visible;
    adopt.mesh = reg.mesh;
    adopt.custom_aabb = reg.custom_aabb;
    bool ok = floats.size() == expected;
    if (fault() == AdoptFault::RegistryMmStride) {
      // The sabotage: the recorded format ignored, PM9's guess from the buffer's stride instead.
      ok = stride_guess_sabotage(reg.instances, floats.size(), &adopt.format, &adopt.colors,
                                 &adopt.custom);
    }
    adopt.buffer = std::move(floats);
    if (!ok) {
      refusal = MultimeshRefusal::Buffer;
    } else {
      materialize(reg.mesh, RefKind::Mesh);  // G8r: the multimesh's mesh, before the entry links it
      adopted = hooks_adopt_multimesh(rid, std::move(adopt));
    }
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (adopted) {
    ++g_res_stats.multimeshes;
  } else if (refuse_locked(rid, Refusal::Multimesh)) {
    // Refused once: a refused multimesh is never read back again this stream (the buffer read is
    // a GPU stall on GLES3 and blocks the main thread on a threaded RenderingServer).
    ++g_res_stats.multimeshes_refused;
    if (refusal == MultimeshRefusal::Preload) {
      ++g_res_stats.refused_preload_multimesh;
    } else if (refusal == MultimeshRefusal::EditedDummy) {
      ++g_res_stats.refused_mm_edited_dummy;
    } else if (refusal == MultimeshRefusal::Buffer) {
      ++g_res_stats.refused_mm_buffer;
    }
  }
  g_res_stats.lookup_ns += now_ns() - t0;
}

// Forgets a freed RID's per-stream refusal (a RID value the engine hands out again starts fresh,
// and the map does not grow with freed resources) and cancels its off-main queue entry (LAR6: the
// drain must not read a freed RID's getter). The registry's own free tap erases its entry.
void adopt_resource_freed(std::uint64_t rid) {
  if (hooks_offmain_standby()) return;
  if (rid == 0) {
    return;
  }
  if (g_node_route_live.load(std::memory_order_seq_cst) || g_res_active.load(std::memory_order_seq_cst)) {
    // VS2: a freed canvas item leaves the node map (RIDs are never reused, so its entry would
    // otherwise stay for the stream; a viewports-only stream has no prune). TAG-only streams
    // keep their own prune (tag_prune_map).
    std::lock_guard<std::mutex> lock(g_node_mutex);
    if (g_item_nodes.erase(rid) != 0) g_tag_entered.erase(rid);
  }
  if (!g_res_active.load(std::memory_order_seq_cst)) {
    return;
  }
  std::unique_ptr<RefSlot> dropped;
  WarmEntry dropped_warm;
  bool warm_present = false;
  bool warm_cancelled = false;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_texture_proofs.erase(rid);
    g_canvas_resource_rids.erase(rid);
    g_texture_draw_items.erase(rid);
    warm_present = g_warm.find(rid) != g_warm.end();
    const auto refused = g_refused.find(rid);
    if (refused != g_refused.end()) {
      if (refused->second == Refusal::Texture)
        g_refused_textures.fetch_sub(1, std::memory_order_release);
      g_refused.erase(refused);
    }
    auto it = g_reload_sources.find(rid);
    if (it != g_reload_sources.end()) {
      dropped = std::move(it->second);
      g_reload_sources.erase(it);
      ++g_reload_stats.dropped_freed;
    }
  }
  if (warm_present) {
#ifdef GRC_ADOPT_TEST
    extern void adopt_test_before_warm_free_classify();
    adopt_test_before_warm_free_classify();
#endif
    const bool known = mirror_instance().knows_texture(rid);
    std::lock_guard<std::mutex> lock(g_res_mutex);
    const auto warm = g_warm.find(rid);
    if (warm != g_warm.end()) {
      dropped_warm = std::move(warm->second);
      g_warm.erase(warm);
      if (dropped_warm.body.task && dropped_warm.body.task->claim.cancel()) {
        ++g_warm_stats.cancelled_freed;
        warm_cancelled = true;
      }
      if (known) ++g_warm_stats.discarded_superseded;
      else ++g_warm_stats.discarded_freed;
      if (dropped_warm.source == WarmSource::Reload) ++g_reload_stats.dropped_freed;
    }
  }
  if (warm_cancelled) {
    dropped_warm.body.task->drop_source();
    warm_counters().note_cancel(warm_now_ns());
  }
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    g_stage_pending.erase(rid);
  }
  bool cancelled = false;
  if (g_queue_nonempty.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    const auto it = g_queued.find(rid);
    if (it != g_queued.end() && it->second != 0) {
      it->second = 0;
      cancelled = true;
    }
  }
  if (cancelled) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    ++g_res_stats.offmain_dropped;
  }
  adopt_emitters_forget(rid);
}

bool adopt_texture_refused(std::uint64_t rid) {
  if (g_refused_textures.load(std::memory_order_acquire) == 0) return false;
  if (hooks_offmain_standby() || !g_res_active.load(std::memory_order_seq_cst)) return false;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  const auto it = g_refused.find(rid);
  return it != g_refused.end() && it->second == Refusal::Texture;
}

bool adopt_texture_replace_registers(std::uint64_t rid) {
  if (!adopt_resources_active() || fault() == AdoptFault::NoResources || is_refused(rid))
    return false;
  const Mirror &m = mirror_instance();
  if (m.knows_item(rid) || m.knows_mesh(rid) || m.knows_multimesh(rid) || m.knows_particles(rid) ||
      m.knows_shader(rid) || m.knows_material(rid))
    return false;
  RegistryKind kind;
  return !registry_on() || !registry_lookup(rid, &kind) || kind == RegistryKind::Texture2d ||
         kind == RegistryKind::TexturePlaceholder;
}

void adopt_texture_replaced(std::uint64_t rid, const RecoverInfo &info) {
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    if (g_stage_pending.erase(rid) != 0)
      g_stage_queue.erase(std::remove(g_stage_queue.begin(), g_stage_queue.end(), rid),
                          g_stage_queue.end());
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  ++g_res_stats.textures;
  ++(info.declared_creation ? g_res_stats.textures_creation : g_res_stats.textures_current);
}

void adopt_texture_recovered(std::uint64_t rid, RecoverPath path, std::uint64_t frame,
                             const RecoverInfo &info) {
  if (g_refused_textures.load(std::memory_order_acquire) == 0) return;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  const auto it = g_refused.find(rid);
  if (it == g_refused.end() || it->second != Refusal::Texture) return;
  g_refused.erase(it);
  g_refused_textures.fetch_sub(1, std::memory_order_release);
  ++g_refusal_counts.recovered;
  if (path == RecoverPath::Replace) {
    ++g_refusal_counts.recovered_replace;
    ++g_res_stats.textures;
    ++g_res_stats.textures_current;
  } else ++g_refusal_counts.recovered_update;
  for (auto &record : g_refusal_records) {
    if (record.rid != rid || record.recovered) continue;
    record.recovered = true;
    record.recovered_path = path == RecoverPath::Replace ? "replace" : "update";
    record.recovered_frame = frame;
    record.recover = info;
    break;
  }
}

std::string adopt_refusals_json(std::uint64_t arm, std::uint64_t frame) {
  std::vector<RefusalRecord> records;
  RefusalCounts counts;
  std::uint64_t dropped = 0;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    records = g_refusal_records;
    counts = g_refusal_counts;
    counts.refused = g_res_stats.textures_refused;
    counts.refused_no_image = g_res_stats.refused_no_image;
    dropped = g_refusal_records_dropped;
  }
  for (auto &record : records) {
    if (!record.recovered)
      record.deps = mirror_instance().recover_dependents(record.rid, kRefusalDependentsCap);
  }
  auto index = mirror_instance().recover_report(kRecoverUnresolvedCap);
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    for (auto &entry : index.unresolved) {
      const auto it = g_refused.find(entry.rid);
      entry.refused = it != g_refused.end() && it->second == Refusal::Texture;
    }
  }
  return refusals_json(records, dropped, counts, index, arm, frame);
}

bool adopt_from_update_begin() {
  if (hooks_offmain_standby()) return false;
  if (!g_res_active.load(std::memory_order_seq_cst) || fault() == AdoptFault::NoResources) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  ++g_res_stats.textures;
  ++g_res_stats.textures_current;
  ++g_res_stats.from_update;
  return true;
}

}  // namespace rs
}  // namespace grc
