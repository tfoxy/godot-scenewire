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
bool is_viewport_hook(size_t id) { return id >= kFirstViewportHook && id <= kLastViewportHook; }
bool is_global_shader_hook(size_t id) {
  return id >= kFirstGlobalShaderHook && id <= kLastGlobalShaderHook;
}

size_t g_hooks_total = kHookCount;
// The registry tracks viewports and proxies when all viewport hooks are available, including in
// standby. GRC_VIEWPORTS=off skips the whole family.
bool g_viewports_enabled = true;
bool g_viewports_hooked = false;

// HTR (rs_texture_release.h): the capture-owned 1x1 FORMAT_L8 Image a released create forwards in
// place of the game's. Made once on the main thread before the vptr store and kept (heap, so no
// static destructor runs it after the engine is gone) until deinitialize; a hook only copies its
// pointer into a Ref the engine then references (SafeRefCount), and the dummy duplicates it.
RefHolder *g_release_placeholder = nullptr;  // its object is rs::texture_release_placeholder()

// --- texture payloads ------------------------
//
// With a stream enabled, texture_2d_create and texture_2d_update copy the Image
// bytes into a canonical GRT1 payload and hash it, on the calling thread
// (loader threads included), before the call is forwarded. No engine reference
// is kept. G2a logs the copy (evidence/resources.jsonl) and keeps no payload;
// G2b2's texture mirror will.

std::atomic<int> g_offmain_inflight{0};


bool g_test_standby_view_off = false;
}  // namespace


void hooks_init_image_binds() {
  if (g_image_binds.resolved) {
    return;
  }
  g_image_binds.resolved = true;
  // Hashes from `extension_api.json` of Godot 4.5.1 (Image is a stable API).
  g_image_binds.get_width = method_bind("Image", "get_width", 3905245786LL);
  g_image_binds.get_height = method_bind("Image", "get_height", 3905245786LL);
  g_image_binds.get_format = method_bind("Image", "get_format", 3847873762LL);
  if (!g_iface.image_get_data)
    g_image_binds.get_data_size = method_bind("Image", "get_data_size", 3905245786LL);
  g_image_binds.available = g_image_binds.get_width != nullptr &&
                            g_image_binds.get_height != nullptr &&
                            g_image_binds.get_format != nullptr &&
                            (g_image_binds.get_data_size || g_iface.image_get_data);
  // Payloads also need the mipmap flag and access to the bytes.
  g_image_binds.has_mipmaps = method_bind("Image", "has_mipmaps", 36873697LL);
  // G8kw: optional; without it a texture worker is never used (the copy stays synchronous).
  g_image_binds.duplicate = method_bind("Resource", "duplicate", 482882304LL);
  g_image_binds.texture_2d_get = method_bind("RenderingServer", "texture_2d_get", 4206205781LL);
  g_image_binds.payload_available = g_image_binds.available &&
                                    g_image_binds.has_mipmaps != nullptr &&
                                    g_iface.image_access();
}

bool hooks_image_details_available() { return g_image_binds.available; }

bool hooks_release_placeholder_create(std::string *why) {
  hooks_init_image_binds();
  if (rs::texture_release_placeholder() != nullptr) {
    return true;
  }
  // Image.create_empty(int, int, bool, Image.Format), static; the hash from 4.5.1's
  // `godot --dump-extension-api`. ptrcall passes int and enum arguments as int64, bool as one byte.
  GDExtensionMethodBindPtr bind = method_bind("Image", "create_empty", 986942177LL);
  if (bind == nullptr) {
    *why = "Image.create_empty bind unavailable";
    return false;
  }
  const int64_t width = 1;
  const int64_t height = 1;
  const uint8_t mipmaps = 0;
  const int64_t format = 0;  // Image::FORMAT_L8; create_empty zero-fills (the evictor's [0])
  const void *args[] = {&width, &height, &mipmaps, &format};
  auto *holder = new RefHolder();
  if (!holder->call_args(bind, nullptr, args) || holder->object() == nullptr) {
    delete holder;
    *why = "Image.create_empty returned no Image";
    return false;
  }
  Ref ref{holder->object()};
  const ImageFacts facts = read_image(&ref);
  if (!facts.ok || facts.width != 1 || facts.height != 1 || facts.format != format ||
      facts.data_size != 1) {
    delete holder;
    *why = "Image.create_empty made no 1x1 L8 image";
    return false;
  }
  g_release_placeholder = holder;
  rs::texture_release_set_placeholder(holder->object());
  return true;
}

void hooks_release_placeholder_drop() {
  rs::texture_release_set_placeholder(nullptr);
  delete g_release_placeholder;  // ~RefHolder drops the reference
  g_release_placeholder = nullptr;
}

bool hooks_image_payload_available() { return g_image_binds.payload_available; }

#if SCENEWIRE_DEV_PATHS
void hooks_set_validation_log(bool on) { g_validation_logs = on; }
#endif

bool hooks_validation_log() { return g_validation_logs; }

OffmainGuard::OffmainGuard(bool enabled, const char *test_site) {
  if (std::this_thread::get_id() == g_main_thread) return;
  previous_standby_ = t_offmain_standby;
  if (t_offmain_standby) {
    standby_ = true;
  } else if (enabled && (rs::mirror_enabled() || rs::resource_log().active())) {
    // Pairs subsequent seq_cst arm-flag reads with disarm's flag clears and counter poll.
    g_offmain_inflight.fetch_add(1, std::memory_order_seq_cst);
    counted_ = true;
  } else {
    standby_ = true;
    if (!g_test_standby_view_off) t_offmain_standby = true;
  }
  const auto ms = g_test_admission_delay_ms.load(std::memory_order_relaxed);
  if (ms != 0) {
    if (counted_) ++t_test_counted_depth;
    if (test_site != nullptr) {
      const char *dir = grc::rs::env("GRC_EVIDENCE_DIR");
      const std::string stem = std::string("admission-") + test_site;
#if SCENEWIRE_DEV_PATHS
      if (dir != nullptr) write_file(path_join(dir, stem + ".json"),
          counted_ ? "{\"counted\":true}" : "{\"counted\":false}");
#endif
      // The fixture releases this hold explicitly; the delay is a bounded fallback on failure.
      for (uint32_t elapsed = 0; elapsed < ms; ++elapsed) {
        if (dir != nullptr) {
          FILE *release = grc::rs::open_file(path_join(dir, stem + ".release"), "r");
          if (release != nullptr) { std::fclose(release); break; }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
  }
}
OffmainGuard::~OffmainGuard() {
  if (standby_) t_offmain_standby = previous_standby_;
  if (counted_) {
    if (g_test_admission_delay_ms.load(std::memory_order_relaxed) != 0) --t_test_counted_depth;
    g_offmain_inflight.fetch_sub(1, std::memory_order_release);
  }
}
bool hooks_offmain_standby() { return t_offmain_standby; }
uint64_t hooks_test_uncounted_accesses() {
  return g_test_uncounted_accesses.load(std::memory_order_relaxed);
}
bool hooks_test_freed_registered() {
  rs::RegistryKind kind;
  const auto rid = g_test_held_free.load(std::memory_order_relaxed);
  return rid != 0 && rs::registry_lookup(rid, &kind);
}
bool hooks_test_inflight_delay(std::unique_lock<std::mutex> *guard) {
  return test_reader_delay(g_test_materialize_delay_ms.load(std::memory_order_relaxed), guard);
}
std::unique_lock<std::mutex> hooks_test_arm_release() {
  if (g_test_inflight_delay_ms.load(std::memory_order_relaxed) == 0 &&
      g_test_materialize_delay_ms.load(std::memory_order_relaxed) == 0) return {};
  std::unique_lock<std::mutex> guard(g_test_reader_mutex);
  ++g_test_released_generation;
#if SCENEWIRE_DEV_PATHS
  g_test_readers_after_release[g_test_released_generation] = 0;
  test_reader_evidence();
#endif
  return guard;
}
int hooks_offmain_inflight() { return g_offmain_inflight.load(std::memory_order_seq_cst); }

void hooks_set_main_thread() { g_main_thread = std::this_thread::get_id(); }

void hooks_set_resource_policy(const rs::FormatPolicy &formats, uint64_t max_payload_bytes,
                               bool limit_cached_decodes) {
  g_resource_policy.formats = formats;
  g_resource_policy.max_payload_bytes = max_payload_bytes;
  g_resource_policy.limit_cached_decodes = limit_cached_decodes;
}

void hooks_set_texture_workers(const rs::TextureWorkerConfig &config) {
  g_texture_worker_min_bytes.store(config.min_bytes, std::memory_order_release);
  g_texture_workers.store(config.workers, std::memory_order_release);
}

void hooks_set_frame(uint64_t frame) { g_frame.store(frame, std::memory_order_relaxed); }

void hooks_set_log_frame(uint64_t frame) { g_log_frame.store(frame, std::memory_order_relaxed); }

uint64_t hooks_current_frame() { return g_frame.load(std::memory_order_relaxed); }

bool hooks_multimesh_planned() { return g_multimesh_hooked; }

bool hooks_particles_planned() { return g_particles_hooked; }

void hooks_set_viewports(bool enabled, bool no_adjacency) {
  g_viewports_enabled = enabled;
  g_viewport_no_adjacency = no_adjacency;
}

bool hooks_viewports_planned() { return g_viewports_hooked; }

void hooks_set_canvas2d(int enabled) {
  g_canvas2d = enabled;
  rs::mirror_instance().set_canvas2d(enabled);
  rs::resource_log().set_canvas2d(enabled);
  rs::registry_set_canvas2d(enabled);
}

bool hooks_canvas2d_planned() {
  if (!g_canvas2d) return false;
  for (const HookId id : {kViewportSetCanvasCullMask, kViewportSetSnap2dTransformsToPixel,
                          kViewportSetSnap2dVerticesToPixel, kCanvasTextureCreate,
                          kCanvasTextureSetChannel, kCanvasTextureSetShadingParameters,
                          kCanvasTextureSetTextureFilter, kCanvasTextureSetTextureRepeat,
                          kGlobalShaderParameterAdd, kGlobalShaderParameterRemove,
                          kGlobalShaderParameterSet, kGlobalShaderParameterSetOverride}) {
    if (g_skipped[id] || g_omitted[id]) return false;
  }
  if (g_canvas2d >= 2) {
    for (const auto &spec : kSpecs) {
      if (spec.id >= kSkeletonCreate && spec.id <= kSkeletonBatch && g_omitted[spec.id]) return false;
    }
    if (g_omitted[kAttachSkeleton]) return false;
  }
  if (g_canvas2d >= 3) {
    for (const auto &spec : kSpecs) {
      if (spec.id >= kLightCreate && g_omitted[spec.id]) return false;
    }
    for (HookId id : {kCanvasLightAttachToCanvas, kViewportAttachCanvas, kViewportRemoveCanvas}) {
      if (g_omitted[id] || g_skipped[id]) return false;
    }
  }
  return true;
}

std::string hooks_canvas2d_refusal(bool headless, bool pump) {
  if (g_canvas2d < 2) return {};
  if (!hooks_canvas2d_planned()) {
    for (const auto &spec : kSpecs) {
      const bool skeleton = (spec.id >= kSkeletonCreate && spec.id <= kSkeletonBatch) ||
                            spec.id == kAttachSkeleton;
      const bool light = g_canvas2d >= 3 &&
                         (spec.id >= kLightCreate || spec.id == kCanvasLightAttachToCanvas ||
                          spec.id == kViewportAttachCanvas || spec.id == kViewportRemoveCanvas);
      if ((skeleton && g_omitted[spec.id]) || (light && (g_omitted[spec.id] || g_skipped[spec.id])))
        return std::string("canvas2d-hooks-unavailable: ") + spec.name;
    }
    return "canvas2d-hooks-unavailable";
  }
  if (headless && !pump) return "canvas2d-predraw-pump-required: GRC_PREDRAW_PUMP=1";
  return {};
}

void hooks_set_viewports_live() {
  g_viewports_live.store(g_viewports_hooked, std::memory_order_relaxed);
}

bool hooks_viewports_live() { return g_viewports_live.load(std::memory_order_relaxed); }

// VS2: the adoption and node-route taps that mint or re-version texture ids, through the mirror and
// the hook log together under the texture order lock, as every identity tap is.
void hooks_adopt_viewport(const rs::Mirror::AdoptedViewport &viewport, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().adopt_viewport(viewport, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().viewport_adopt(tap_context(), viewport.rid, viewport.default_proxy);
  }
}

void hooks_adopt_proxy(uint64_t proxy, uint64_t base, uint64_t viewport, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().adopt_proxy(proxy, base, viewport, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().proxy_adopt(tap_context(), proxy, base, viewport);
  }
}

void hooks_seed_mirror_scenarios(uint64_t frame) {
  if (!streaming() || !g_viewports_live.load(std::memory_order_relaxed)) return;
  std::vector<std::pair<uint64_t, uint64_t>> members;
  // Held across the mirror call (g_scenario_mutex, then the mirror's; no path takes them the other
  // way): a concurrent instance tap either lands in the copy or reaches the mirror after the seed,
  // whose merge never overrides a membership the mirror's own tap already holds.
  std::lock_guard<std::mutex> lock(g_scenario_mutex);
  members.assign(g_instance_scenario.begin(), g_instance_scenario.end());
  mirror().seed_scenario_instances(members, frame);
}

bool hooks_scenario_has_instance(uint64_t scenario) {
  std::lock_guard<std::mutex> lock(g_scenario_mutex);
  return scenario != 0 && g_scenario_instances.count(scenario) != 0;
}

void hooks_adopt_placeholder(uint64_t rid, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().adopt_placeholder(rid, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().placeholder_adopt(tap_context(), rid);
  }
}

void hooks_proxy_node_route_result(uint64_t proxy, uint64_t viewport, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().proxy_node_route_result(proxy, viewport, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().proxy_node_route(tap_context(), proxy, viewport);
  }
}

void hooks_adopt_viewport_texture(uint64_t viewport, uint64_t rt, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().viewport_get_texture(viewport, rt, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().viewport_get_texture(tap_context(), viewport, rt, false);
  }
}

void hooks_reresolve_proxy(uint64_t proxy, uint64_t base, uint64_t viewport, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().texture_proxy_update(proxy, base, viewport, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().texture_proxy_update(tap_context(), proxy, base, viewport, false);
  }
}

void hooks_set_shader_time_carried(bool carried) {
  g_shader_time_carried.store(carried, std::memory_order_relaxed);
}

static bool adopt_texture_body(uint64_t rid, const rs::PayloadCopy &copy, rs::PayloadPtr bytes,
                                const rs::TextureJobPtr &job, rs2::AdoptedContent content,
                                const char *source, int64_t source_format,
                                int64_t source_data_bytes, bool *decoded) {
  std::lock_guard<std::mutex> order(g_texture_order);
  if (mirror().knows_texture(rid)) {
    return false;  // a loader thread created or adopted it meanwhile
  }
  mirror().texture_adopt(rid, copy, std::move(bytes), content, current_frame(), job);
  adopt_size_override(rid);
  resources().texture_adopt(tap_context(), rid, copy,
                            content == rs2::AdoptedContent::Current ? "current" : "creation",
                            source, job);
  // An adopted tier texture keeps its dummy copy until a later release; account for its bytes.
  if ((rs::texture_release_flags() & rs::kReleaseActive) != 0 && rs::release_tier(source_format)) {
    rs::note_kept_adopted(source_data_bytes);
  }
  if (decoded != nullptr) {
    *decoded = copy.status == "ok" && copy.source_format >= 0;
  }
  return true;
}

bool hooks_adopt_texture(uint64_t rid, void *image_object, rs2::AdoptedContent content,
                         const char *source, bool *decoded) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (decoded != nullptr) {
    *decoded = false;
  }
  if (rid == 0 || image_object == nullptr || !streaming() || !log_active()) {
    return false;
  }
  const uint64_t t_hook = now_ns();
  Ref image{image_object};
  const ImageFacts facts = read_image(&image);
  rs::PayloadPtr bytes;
  rs::TextureJobPtr job;
  rs::PayloadCopy copy = copy_payload(facts, &image, &bytes, &job);
  if (job != nullptr) {
    copy.hook_ns = static_cast<int64_t>(now_ns() - t_hook);
  }
  return adopt_texture_body(rid, copy, std::move(bytes), job, content, source,
                            facts.format, facts.data_size, decoded);
}

rs::PayloadCopy hooks_flipbook_texture_copy(void *image_object, rs::PayloadPtr *bytes,
                                            rs::TextureJobPtr *job) {
  if (!image_object) return {};
  Ref image{image_object};
  return copy_payload(read_image(&image), &image, bytes, job);
}

bool hooks_warm_texture(void *image_object, rs::WarmBody *out) {
  if (image_object == nullptr) return false;
  Ref image{image_object};
  const ImageFacts facts = read_image(&image);
  out->copy = copy_payload(facts, &image, &out->bytes, &out->job, &out->task);
  out->source_format = facts.format;
  out->source_data_bytes = facts.data_size;
  return true;
}

bool hooks_adopt_texture_warm(uint64_t rid, rs::WarmBody body, rs2::AdoptedContent content,
                              const char *source, bool *decoded) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (decoded != nullptr) *decoded = false;
  if (rid == 0 || !streaming() || !log_active()) return false;
  return adopt_texture_body(rid, body.copy, std::move(body.bytes), body.job, content, source,
                            body.source_format, body.source_data_bytes, decoded);
}

bool hooks_warm_promote(const std::shared_ptr<rs::WarmTaskBase> &task) {
  return task != nullptr && task->claim.state() == rs::WarmClaim::kQueued &&
         rs::texture_worker_pool().submit_front([task] { task->run(); }, false);
}

// --- Adoption (rs_adopt.h): pre-arm shaders and materials ---------

bool hooks_reload_scope_begin() {
  if (std::this_thread::get_id() != g_main_thread || t_internal || t_reload_scope) return false;
  for (auto &rid : g_reload_temps) rid = 0;
  g_reload_temp_count = 0;
  g_reload_creates = 0;
  g_reload_frees = 0;
  g_reload_extra = 0;
  g_internal_any.fetch_add(1, std::memory_order_relaxed);
  t_reload_scope = true;
  return true;
}

void hooks_reload_scope_end(ReloadScopeCounts *out) {
  if (!t_reload_scope) return;
  t_reload_scope = false;
  g_internal_any.fetch_sub(1, std::memory_order_relaxed);
  if (out != nullptr) *out = {g_reload_creates, g_reload_frees, g_reload_extra};
}

void hooks_internal_begin(std::string *code_out, uint64_t *rid_out) {
  if (!t_internal) g_internal_any.fetch_add(1, std::memory_order_relaxed);
  t_internal = true;
  t_internal_code = code_out;
  t_internal_rid = rid_out;
}

void hooks_internal_end() {
  const bool was_internal = t_internal;
  t_internal = false;
  t_internal_code = nullptr;
  t_internal_rid = nullptr;
  if (was_internal) g_internal_any.fetch_sub(1, std::memory_order_relaxed);
}

bool hooks_adopt_multimesh(uint64_t rid, rs::Mirror::MultimeshAdopt adopt) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming()) {
    return false;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
#if SCENEWIRE_DEV_PATHS
  // The hook-log line reads only the scalars: the read-back buffer moves into the mirror.
  rs::Mirror::MultimeshAdopt facts;
  facts.instances = adopt.instances;
  facts.format = adopt.format;
  facts.colors = adopt.colors;
  facts.custom = adopt.custom;
  facts.indirect = adopt.indirect;
  facts.visible = adopt.visible;
  facts.mesh = adopt.mesh;
#endif
  const rs::Mirror::MultimeshCall r =
      mirror().multimesh_adopt(rid, std::move(adopt), current_frame());
  if (!r.known) {
    return false;
  }
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    rs::MultimeshArgs args;
    args.i64("instances", static_cast<int64_t>(facts.instances));
    args.i64("format", static_cast<int64_t>(facts.format));
    args.boolean("colors", facts.colors);
    args.boolean("custom", facts.custom);
    args.boolean("indirect", facts.indirect);
    args.i64("visible", static_cast<int64_t>(facts.visible));
    args.rid("mesh", facts.mesh);
    resources().multimesh_call(tap_context(), "multimesh_adopt", rid, r.id, r.accepted, r.version,
                               args, false);
  }
#endif
  return true;
}

bool hooks_adopt_canvas_texture(uint64_t rid, uint64_t diffuse, uint64_t normal, uint64_t specular,
                                int32_t filter, int32_t repeat, const rs::CanvasShading &shading) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming() || !log_active()) {
    return false;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  if (mirror().knows_texture(rid)) {
    return false;
  }
  mirror().canvas_texture_adopt(rid, diffuse, normal, specular, filter, repeat, current_frame(),
                                shading);
  resources().canvas_texture_create(tap_context(), rid, false);
  resources().canvas_texture_set_channel(tap_context(), rid, 0, diffuse, false);
  if (normal != 0) resources().canvas_texture_set_channel(tap_context(), rid, 1, normal, false);
  if (specular != 0) resources().canvas_texture_set_channel(tap_context(), rid, 2, specular, false);
  // LAR1 (design O4, verified): the mirror's adopt carries filter and repeat, and so does the
  // resource log now, for a non-default value (a fresh CanvasTexture is DEFAULT for both).
  if (filter != 0) resources().canvas_texture_set_filter(tap_context(), rid, filter, false);
  if (repeat != 0) resources().canvas_texture_set_repeat(tap_context(), rid, repeat, false);
  if (g_canvas2d) {
    resources().canvas_texture_set_shading(tap_context(), rid, shading.color, shading.shininess,
                                           false);
    resources().canvas_texture_adopted(tap_context(), rid);
  }
  return true;
}

bool hooks_adopt_particles(uint64_t rid, const rs::Mirror::ParticlesAdopt &adopt) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming()) {
    return false;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  const rs::Mirror::ParticlesCall r = mirror().particles_adopt(rid, adopt, current_frame());
  if (!r.known) {
    return false;
  }
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    rs::MultimeshArgs args;
    args.i64("restarts", static_cast<int64_t>(r.restarts));
    resources().particles_call(tap_context(), "particles_adopt", rid, r.id, r.accepted, r.version,
                               args, false);
  }
#endif
  return true;
}

void hooks_adopt_particles_subemitter(uint64_t particles, uint64_t subemitter) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (!streaming()) {
    return;
  }
  rs::Mirror::ParticlesArgs a;
  a.rid = subemitter;
  std::lock_guard<std::mutex> order(g_texture_order);
  [[maybe_unused]] const rs::Mirror::ParticlesCall r =
      mirror().particles_call(particles, PtOp::SetSubemitter, a, current_frame());
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    resources().particles_call(tap_context(), "particles_adopt_subemitter", particles, r.id,
                               r.accepted, r.version,
                               rs::MultimeshArgs().id("subemitter", r.ref_id), false);
  }
#endif
}

bool hooks_adopt_shader(uint64_t rid, const std::string &code) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming() || !log_active()) {
    return false;
  }
  rs::ShaderCodeInput input;
  input.copy = copy_shader_code_text(code, now_ns(), &input.bytes);
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming() || !log_active()) return false;
  if (mirror().knows_shader(rid)) {
    return false;
  }
  mirror().shader_adopt(rid, input, current_frame());
  mirror().judge_shader_copy(rid, &input.copy);
#if SCENEWIRE_DEV_PATHS
  if (g_test_admission_delay_ms.load(std::memory_order_relaxed) != 0) {
    const char *dir = grc::rs::env("GRC_EVIDENCE_DIR");
    if (dir != nullptr) write_file(path_join(dir, "admission-adopted-code.txt"), code);
  }
#endif
  resources().shader_create_from_code(tap_context(), rid, input.copy, false);
  return true;
}

void hooks_log_global_verdicts() {
  // The shader hooks hold this order across their mirror and log calls, so each verdict taken here
  // names entries that the log holds.
  std::lock_guard<std::mutex> order(g_texture_order);
  for (const rs::GlobalShaderVerdict &verdict : mirror().take_global_shader_verdicts()) {
    resources().shader_rejudged(tap_context(), verdict);
  }
}

bool hooks_adopt_shader_refused(uint64_t rid, rs2::ShaderReason reason) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming() || !log_active()) {
    return false;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming() || !log_active()) return false;
  if (mirror().knows_shader(rid)) {
    return false;
  }
  mirror().shader_adopt_refused(rid, reason, current_frame());
  resources().shader_create(tap_context(), rid, false);
  return true;
}

void hooks_adopt_default_texture(uint64_t shader, const std::string &name, uint64_t texture,
                                 int32_t index, rs::TextureProof proof) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (shader == 0 || !streaming() || !log_active()) {
    return;
  }
  rs::materialize_param_texture(texture, true, proof);
  std::lock_guard<std::mutex> order(g_texture_order);
  mirror().shader_set_default_texture_parameter(shader, name, texture, index, current_frame());
  resources().shader_set_default_texture_parameter(tap_context(), shader, name, texture, index,
                                                    false);
}

bool hooks_adopt_material(uint64_t material, uint64_t shader,
                          const std::vector<rs::AdoptParam> &params) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (material == 0 || !streaming() || !log_active()) {
    return false;
  }
  std::vector<std::pair<rs::DecodedParam, rs::MaterialParamCopy>> decoded(params.size());
  for (std::size_t i = 0; i < params.size(); ++i) {
    decoded[i].second = decode_material_param(params[i].variant, &decoded[i].first);
    if (decoded[i].first.type == "rid" && decoded[i].first.status == "ok") {
      rs::materialize_param_texture(decoded[i].first.tex_rid, false, params[i].texture_proof);
    }
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  if (mirror().knows_material(material)) {
    return false;
  }
  const uint64_t frame = current_frame();
  mirror().material_adopt(material, frame);
  resources().material_create(tap_context(), material, false);
  if (shader != 0) {
    mirror().material_set_shader(material, shader, frame);
    resources().material_set_shader(tap_context(), material, shader, false);
  }
  for (std::size_t i = 0; i < params.size(); ++i) {
    mirror().material_set_param(material, params[i].name, decoded[i].first, frame);
    resources().material_set_param(tap_context(), material, params[i].name, decoded[i].second,
                                   false);
  }
  return true;
}

void hooks_adopt_item_material(uint64_t item, uint64_t material) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (!streaming()) {
    return;
  }
  mirror().set_material(item, material, current_frame());
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    resources().canvas_item_set_material(tap_context(), item, material);
  }
#endif
}

void hooks_adopt_material_shader(uint64_t material, uint64_t shader) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (!streaming() || !log_active()) {
    return;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  mirror().material_set_shader(material, shader, current_frame());
  resources().material_set_shader(tap_context(), material, shader, false);
}

void hooks_adopt_instance_param(uint64_t item, const std::string &name, const void *variant) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (!streaming()) {
    return;
  }
#if SCENEWIRE_DEV_PATHS
  const uint64_t decode_start = now_ns();
#endif
  const rs::DecodedParam decoded = rs::decode_variant(variant);
#if SCENEWIRE_DEV_PATHS
  const uint64_t decode_ns = now_ns() - decode_start;
#endif
  if (decoded.type == "rid" && decoded.status == "ok") {
    rs::materialize_param_texture(decoded.tex_rid);
  }
  mirror().set_instance_shader_parameter(item, name, decoded, current_frame());
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    const rs::MaterialParamCopy copy = describe_material_param(decoded, decode_ns);
    resources().canvas_item_set_instance_shader_parameter(tap_context(), item, name, copy);
  }
#endif
}

namespace {

// The function to put in a slot. A hook forwards with its own signature, so a method whose
// signature differs between engines has one thunk per signature; kSpecs holds 4.5.1's.
void *hook_for_engine(const HookSpec &spec) {
  const EngineProfile &engine = engine_profile();
  if (engine.short_canvas_and_multimesh_calls) {
    switch (spec.id) {
      case kAddRect: return add_rect_no_aa_thunk();
      case kAddCircle: return add_circle_no_aa_thunk();
      case kAddMultiline: return add_multiline_no_aa_thunk();
      case kMultimeshAllocateData: return multimesh_allocate_data_direct_thunk();
      default: break;
    }
  }
  if (engine.compact_surface) {
    if (spec.id == kMeshAddSurface) return mesh_add_compact_surface_thunk();
    if (spec.id == kMeshCreateFromSurfaces) return mesh_create_from_compact_surfaces_thunk();
  }
  if (spec.id == kViewportSetSize && engine.viewport_size_has_view_count) {
    return viewport_set_size_views_thunk();
  }
  if (spec.id == kParticlesRequestProcessTime && engine.particle_process_time_has_residual) {
    return particles_request_process_time_residual_thunk();
  }
  return spec.hook;
}

}  // namespace

bool hooks_plan(const Calibration &calib, HookPlan *plan) {
  *plan = HookPlan();
  g_planned_names.clear();
  g_omitted_names.clear();
  // the path notes are kept only under a cache directory. The
  // texture_set_path hook itself is planned always, so session.capture.hooks_planned names it.
  const char *cache_dir = grc::rs::env("GRC_TEXTURE_CACHE_DIR");
  g_path_hook_records = cache_dir != nullptr && cache_dir[0] != '\0';
  g_canvas_group_mode_invalid.store(0);
  g_viewport_view_count_other.store(0);
  g_particle_residual_nonzero.store(0);
#if SCENEWIRE_DEV_PATHS
  for (size_t i = 0; i < kHookCount; ++i) {
    g_mm_seen[i].store(0);
    g_mm_accepted[i].store(0);
    g_mm_changed[i].store(0);
    g_pt_seen[i].store(0);
    g_pt_accepted[i].store(0);
    g_pt_changed[i].store(0);
  }
#endif
  g_hooks_total = kHookCount;
  for (const HookSpec &spec : kSpecs) {
    const int64_t index = calib.slot(spec.name);
    const bool required = spec.id < kRequiredHookCount;
    g_omitted[spec.id] = false;
    g_skipped[spec.id] = false;
    if ((spec.id >= kSkeletonCreate && spec.id <= kSkeletonBatch &&
         (g_canvas2d < 2 || (spec.id == kSkeletonBatch && engine_profile().slots != kForkSlots))) ||
        (spec.id >= kLightCreate && g_canvas2d < 3)) {
      g_skipped[spec.id] = true;
      --g_hooks_total;
      continue;
    }
    if (spec.id == kSync && !engine_profile().sync_hook) {
      // Neither planned nor omitted where the frame callback follows every iteration.
      g_skipped[spec.id] = true;
      --g_hooks_total;
      continue;
    }
    if (is_global_shader_hook(spec.id) && !g_canvas2d) {
      // Without GRC_CANVAS2D these are neither planned nor omitted.
      g_skipped[spec.id] = true;
      --g_hooks_total;
      continue;
    }
    if (is_viewport_hook(spec.id) && !g_viewports_enabled &&
        !(g_canvas2d && rs::root_view_hook(spec.name))) {
      // VS2 (viewport-surfaces-design.md D3, D6): planned by capability at every version;
      // GRC_VIEWPORTS=off leaves the family neither planned nor omitted. canvas2d keeps the
      // root view's setters.
      g_skipped[spec.id] = true;
      --g_hooks_total;
      continue;
    }
    if (index < 0) {
      if (required) {
        if (plan->missing_required.empty()) {
          plan->missing_required = spec.name;
        }
      } else {
        g_omitted[spec.id] = true;
        plan->omitted.push_back(spec.name);
      }
      continue;
    }
    SlotReplacement replacement;
    replacement.index = static_cast<size_t>(index);
    replacement.hook = hook_for_engine(spec);
    replacement.original_out = &g_original[spec.id];
    // LS1 (rs_standby.h): also installed in the standby table.
    replacement.standby = rs::standby_hook(spec.name, g_canvas2d);
    replacement.lean_hook = lean_hook(spec.id);
    plan->replacements.push_back(replacement);
    plan->planned.push_back(spec.name);
  }
  g_planned_names = plan->planned;
  g_omitted_names = plan->omitted;
  g_size_override_hooked = !g_skipped[kTextureSetSizeOverride] && !g_omitted[kTextureSetSizeOverride];
  // Advertise multimesh support only when the calibration supplies the whole hook family.
  g_multimesh_hooked = true;
  for (size_t id = kFirstMultimeshHook; id <= kLastMultimeshHook; ++id) {
    g_multimesh_hooked = g_multimesh_hooked && !g_skipped[id] && !g_omitted[id];
  }
  // Particle commands likewise need the whole hook family.
  g_particles_hooked = true;
  for (size_t id = kFirstParticlesHook; id <= kLastParticlesHook; ++id) {
    g_particles_hooked = g_particles_hooked && !g_skipped[id] && !g_omitted[id];
  }
  // The viewport hook family is indivisible. A missing slot makes viewport capture unavailable.
  g_viewports_hooked = g_viewports_enabled;
  for (size_t id = kFirstViewportHook; id <= kLastViewportHook; ++id) {
    g_viewports_hooked = g_viewports_hooked && !g_skipped[id] && !g_omitted[id];
  }
  g_viewports_live.store(false, std::memory_order_relaxed);
  // P3-CK: the shader clock sums the hooked draws' steps once the host draws (rs_shader_clock.h).
  rs::shader_clock_set_draw_hooked(!g_skipped[kDraw] && !g_omitted[kDraw]);
  return plan->missing_required.empty();
}

std::size_t hooks_release_arm() {
  rs::RidMap<std::vector<MeshSurfaceBuffer>> meshes;
  {
    std::lock_guard<std::mutex> order(g_texture_order);
    std::lock_guard<std::mutex> lock(g_mutex);
    std::swap(meshes, g_mesh_buffers);
  }
  {
    // Release the arm's cache evidence notes.
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    std::map<uint64_t, CacheNote>().swap(g_cache_notes);
    g_cache_pending.clear();
    g_set_path_calls.clear();
  }
  g_shader_time_carried.store(false, std::memory_order_relaxed);
  return meshes.size();
}

std::size_t hooks_mesh_buffers_held() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_mesh_buffers.size();
}

void hooks_set_test_inflight_delay_ms(uint32_t ms, bool materialize, bool admission) {
  g_test_admission_probe = admission && ms != 0;
  g_test_admission_delay_ms.store(admission ? ms : 0, std::memory_order_relaxed);
  const char *fault = GRC_TEST_SWITCH("GRC_REARM_FAULT");
  g_test_standby_view_off = admission && fault != nullptr && std::strcmp(fault, "standby-view-off") == 0;
  g_test_hot_view_off = admission && fault != nullptr && std::strcmp(fault, "hot-view-off") == 0;
  if (admission) ms = 0;
  g_test_inflight_delay_ms.store(materialize ? 0 : ms, std::memory_order_relaxed);
  g_test_materialize_delay_ms.store(materialize ? ms : 0, std::memory_order_relaxed);
}

std::string hooks_plan_detail(const HookPlan &plan) {
  std::string detail = std::to_string(plan.planned.size()) + " of " +
                       std::to_string(static_cast<size_t>(g_hooks_total)) + " hooks named by the record";
  if (!plan.missing_required.empty()) {
    detail += "; required hook missing: " + plan.missing_required;
  }
  if (!plan.omitted.empty()) {
    detail += "; omitted (record predates them): ";
    for (size_t i = 0; i < plan.omitted.size(); ++i) {
      detail += (i == 0 ? "" : ",") + plan.omitted[i];
    }
  }
  return detail;
}

void hooks_attachment_release() {
  {
    std::lock_guard<std::mutex> lock(g_array_params_mutex);
    decltype(g_array_params)().swap(g_array_params);
  }
  {
    std::lock_guard<std::mutex> lock(g_scenario_mutex);
    decltype(g_instance_scenario)().swap(g_instance_scenario);
    decltype(g_scenario_instances)().swap(g_scenario_instances);
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  std::vector<RectCapture>().swap(g_rects);
  std::vector<PolygonCapture>().swap(g_polygons);
  std::vector<ImageCapture>().swap(g_creates);
  std::vector<ImageCapture>().swap(g_updates);
  auto reset = [](auto &log) {
    const auto cap = log.cap;
    log = std::remove_reference_t<decltype(log)>();
    log.cap = cap;
  };
  auto clear = [&](auto &... logs) { (reset(logs), ...); };
  clear(g_triangle_arrays, g_primitives, g_polylines,
        g_nine_patches, g_lines, g_circles,
        g_add_set_transforms, g_set_transforms, g_set_modulates,
        g_add_meshes, g_add_multimeshes, g_canvas_item_creates,
        g_canvas_item_clears, g_set_materials, g_mesh_creates,
        g_mesh_surfaces, g_vertex_regions, g_attribute_regions,
        g_mesh_clears, g_mesh_aabbs, g_shader_creates,
        g_shader_codes, g_material_params, g_frees,
        g_viewport_attaches, g_viewport_canvas_transforms, g_canvas_creates,
        g_set_parents, g_set_visibles, g_set_clips,
        g_set_custom_rects, g_set_self_modulates, g_set_visibility_layers,
        g_set_z_indices, g_set_draw_indices, g_set_z_as_relatives,
        g_set_draw_behinds, g_texture_rects, g_texture_rect_regions,
        g_placeholder_creates, g_texture_replaces, g_canvas_texture_creates,
        g_viewport_texture_filters, g_viewport_texture_repeats, g_canvas_texture_filters,
        g_canvas_texture_repeats, g_item_texture_filters, g_item_texture_repeats,
        g_canvas_texture_channels, g_msdf_rects, g_lcd_rects,
        g_clip_ignores, g_mesh_create_from_surfaces_calls, g_skin_regions,
        g_index_regions, g_mesh_surface_removes, g_multilines,
        g_add_particles, g_animation_slices, g_attach_skeletons,
        g_shader_create_calls, g_shader_default_textures, g_material_create_calls,
        g_material_create_from_shader_calls, g_material_set_shaders, g_canvas_set_modulates,
        g_set_use_parent_materials, g_set_instance_shader_parameters, g_canvas_light_attaches,
        g_viewport_remove_canvases, g_viewport_global_canvas_transforms, g_canvas_stackings,
        g_canvas_item_mirrorings, g_canvas_item_repeats, g_canvas_set_parents);
}

void hooks_lean_close() { g_lean_admission.close(); }
bool hooks_lean_drained() { return g_lean_admission.drained(); }

void hooks_attachment_close() { g_attachment_admission.close(); }
bool hooks_attachment_drained() { return g_attachment_admission.drained(); }
void hooks_attachment_open() { g_attachment_admission.open(); }
uint64_t hooks_entries() { return g_hook_entries.load(std::memory_order_relaxed); }
void hooks_attachment_reset() {
  hooks_attachment_release();
  g_canvas_group_mode_invalid.store(0, std::memory_order_relaxed);
  g_viewport_view_count_other.store(0, std::memory_order_relaxed);
  g_particle_residual_nonzero.store(0, std::memory_order_relaxed);
  g_mesh_region_rehashes.store(0, std::memory_order_relaxed);
  g_hook_entries.store(0, std::memory_order_relaxed);
  for (auto &v : g_count) v.store(0, std::memory_order_relaxed);
#if SCENEWIRE_DEV_PATHS
  for (auto *array : {g_mm_seen, g_mm_accepted, g_mm_changed, g_pt_seen, g_pt_accepted, g_pt_changed})
    for (size_t i = 0; i < kHookCount; ++i) array[i].store(0, std::memory_order_relaxed);
#endif
  g_frame.store(1, std::memory_order_relaxed);
  g_log_frame.store(0, std::memory_order_relaxed);
  hooks_reset_texture_cache_notes();
}

std::map<std::string, uint64_t> hooks_method_counts() {
  std::map<std::string, uint64_t> out;
  for (const auto &spec : kSpecs) {
    if (is_global_shader_hook(spec.id) && !g_canvas2d) continue;  // no such hook in this run
    if (spec.id >= kSync && g_skipped[spec.id]) continue;
    out[spec.name] = g_count[spec.id].load(std::memory_order_relaxed);
  }
  return out;
}

uint64_t hooks_total_calls() {
  uint64_t total = 0;
  for (const std::atomic<uint64_t> &count : g_count) {
    total += count.load();
  }
  return total;
}

}  // namespace grc
