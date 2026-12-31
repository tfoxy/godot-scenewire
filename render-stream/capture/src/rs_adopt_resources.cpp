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

namespace {
// ===================================================================== G8r: resources by RID
//
//  and rs_adopt.h. Everything below runs inside a hook, before its mirror
// tap, so it never holds a hook lock while it calls the engine (the TextServer read-back may
// itself flush a page through the hooked texture_2d_update).

thread_local bool t_res_inside = false;
}  // namespace

namespace rs_adopt_impl {
constexpr std::uint8_t kQueuedLightTexture = 2;

void queue_offmain(std::uint64_t rid, RefKind ref, bool track_light_pending) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (!g_res_active.load(std::memory_order_seq_cst)) return;
  if (track_light_pending) mirror_instance().texture_stage_pending(rid);
  {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    if (!g_res_active.load(std::memory_order_seq_cst)) return;
    const auto it = g_queued.find(rid);
    if (it != g_queued.end() && it->second != 0) {
      if (track_light_pending) it->second = kQueuedLightTexture;
      return;  // already queued
    }
    g_queued[rid] = track_light_pending ? kQueuedLightTexture : 1;
    g_queue.emplace_back(rid, ref);
    g_queue_nonempty.store(true, std::memory_order_release);
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  ++g_res_stats.offmain_queued;
}
}  // namespace rs_adopt_impl

namespace {
void queue_reset() {
  std::lock_guard<std::mutex> lock(g_queue_mutex);
  g_queue.clear();
  g_queued.clear();
  g_queue_nonempty.store(false, std::memory_order_release);
}

bool g_stage_on = false, g_stage_first_drain = true;
std::uint64_t g_stage_arm_ns = 0;
}  // namespace

namespace rs_adopt_impl {
bool stage_queue(std::uint64_t rid) {
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    if (!g_stage_on) return false;
    if (g_stage_pending.insert(rid).second) {
      g_stage_queue.push_back(rid);
      ++g_stage_stats.queued;
    }
  }
  mirror_instance().texture_stage_pending(rid);
  return true;
}

void stage_end() {
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  g_stage_on = false;
  g_stage_queue.clear();
  g_stage_pending.clear();
}

void remember_texture_proof(std::uint64_t rid, TextureProof proof) {
  if (!rid || proof == TextureProof::Unknown) return;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  auto &stored = g_texture_proofs[rid];
  if (stored != TextureProof::Disproven) stored = proof;
}
}  // namespace rs_adopt_impl

namespace {
constexpr std::size_t kDrawItemsPerTexture = 4;

void remember_draw_item(std::uint64_t rid, std::uint64_t item) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  auto &items = g_texture_draw_items[rid];
  if (items.size() < kDrawItemsPerTexture && std::find(items.begin(), items.end(), item) == items.end())
    items.push_back(item);
}
}  // namespace

namespace rs_adopt_impl {
std::vector<std::uint64_t> take_draw_items(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  std::vector<std::uint64_t> items;
  const auto it = g_texture_draw_items.find(rid);
  if (it == g_texture_draw_items.end()) return items;
  items = std::move(it->second);
  g_texture_draw_items.erase(it);
  return items;
}
}  // namespace rs_adopt_impl

namespace {
bool g_warm_pass_done = false;
bool g_warm_complete_noted = false;
std::uint64_t g_warm_jobs = 0, g_warm_pass_end_ns = 0, g_warm_arm_t0_ns = 0;
}  // namespace

namespace rs_adopt_impl {
void warm_reset_locked() {
  g_warm_stats = WarmStats();
  g_warm_census_at_warm = false;
  g_warm_pass_done = g_warm_complete_noted = false;
  g_warm_jobs = g_warm_pass_end_ns = g_warm_arm_t0_ns = 0;
}
}  // namespace rs_adopt_impl

namespace {
std::uint64_t warm_bytes_locked() {
  std::uint64_t bytes = 0;
  g_warm.for_each([&](const auto &entry) { bytes += entry.second.body.coded_bytes(); });
  return bytes;
}
void warm_snapshot_locked() {
  auto &c = warm_counters();
  g_warm_stats.completed = c.done.load(std::memory_order_acquire);
  g_warm_stats.mispredicts = c.mispredicts.load(std::memory_order_relaxed);
  g_warm_stats.warm_work_us = c.work_ns.load(std::memory_order_relaxed) / 1000;
  g_warm_stats.held_entries = g_warm.size();
  g_warm_stats.warm_balanced = warm_balanced(g_warm_stats);
}

// Refresh RID/path identities on demand; cached refs never survive a lookup. A freed resource
// leaves its path in the inventory so a later load at that path can be found without a walk.
void revalidate_census_textures() {
  void *loader = singleton_object("ResourceLoader");
  if (!loader) return;
  std::unordered_map<std::uint64_t, std::string> compressed, canvas;
  for (const auto &entry : g_census.paths) {
    if (entry.kind != CensusKind::Compressed && entry.kind != CensusKind::Canvas) continue;
    OwnedString path(entry.path);
    const GDExtensionConstTypePtr args[] = {path.data};
    std::uint8_t cached = 0;
    ptrcall(kLoaderHasCached, loader, args, &cached);
    if (!cached) continue;
    RefSlot res;
    cached_ref(loader, args, &res.slot);
    void *object = res.object();
    if (!object) continue;
    void *tag = Tags::tag(entry.kind == CensusKind::Compressed ? "CompressedTexture2D" : "CanvasTexture");
    if (!tag || !as(object, tag)) continue;
    const auto rid = get_rid(kResourceGetRid, object);
    if (rid) (entry.kind == CensusKind::Compressed ? compressed : canvas)[rid] = entry.path;
  }
  g_census.compressed = std::move(compressed);
  g_census.canvas_textures = std::move(canvas);
}
}  // namespace

bool parse_adopt_fault(const char *value, bool adopt, AdoptFault *out, std::string *error) {
  *out = AdoptFault::None;
  const std::string text = value != nullptr ? value : "";
  if (text.empty()) {
    return true;
  }
#if SCENEWIRE_DEV_PATHS
  if (text == "hold-off-skip-republish") {
    *out = AdoptFault::HoldOffSkipRepublish;
  } else if (text == "hold-off") {
    *out = AdoptFault::HoldOff;
  } else if (text == "warm-off") {
    *out = AdoptFault::WarmOff;
  } else if (text == "no-resources") {
    *out = AdoptFault::NoResources;
  } else if (text == "atlas-from-dummy") {
    *out = AdoptFault::AtlasFromDummy;
  } else if (text == "claim-current") {
    *out = AdoptFault::ClaimCurrent;
  } else if (text == "no-include-path") {
    *out = AdoptFault::NoIncludePath;
  } else if (text == "no-particles") {
    *out = AdoptFault::NoParticles;
  } else if (text == "registry-off") {
    *out = AdoptFault::RegistryOff;
  } else if (text == "registry-mm-stride") {
    *out = AdoptFault::RegistryMmStride;
  } else if (text == "registry-keep-freed") {
    *out = AdoptFault::RegistryKeepFreed;
  } else if (text == "registry-skip-params") {
    *out = AdoptFault::RegistrySkipParams;
  } else if (text == "registry-drop-binding") {
    *out = AdoptFault::RegistryDropBinding;
  } else if (text == "registry-skip-particles") {
    *out = AdoptFault::RegistrySkipParticles;
  } else if (text == "reload-off") {
    *out = AdoptFault::ReloadOff;
  } else if (text == "reload-skip-verify") {
    *out = AdoptFault::ReloadSkipVerify;
  } else if (text == "skip-htr-restore") {
    *out = AdoptFault::SkipHtrRestore;
  } else if (text == "registry-queue-drop") {
    *out = AdoptFault::RegistryQueueDrop;
  } else {
    *error = "invalid GRC_ADOPT_FAULT=" + text +
             " (expected no-resources, atlas-from-dummy, claim-current, no-include-path, "
             "no-particles, registry-off, registry-keep-freed, registry-mm-stride, "
             "registry-skip-params, registry-drop-binding, registry-skip-particles, "
             "registry-queue-drop, reload-off, reload-skip-verify, skip-htr-restore, warm-off, hold-off or hold-off-skip-republish)";
    return false;
  }
  if (!adopt) {
    *error = "GRC_ADOPT_FAULT=" + text + " acts on lazy adoption; set GRC_ADOPT=arm";
    return false;
  }
  return true;
#else
  // Release builds read no fault switch (GRC_TEST_SWITCH), so `value` is always unset there.
  (void)adopt;
  (void)error;
  return true;
#endif
}

const char *adopt_fault_name(AdoptFault f) {
  switch (f) {
  case AdoptFault::HoldOffSkipRepublish: return "hold-off-skip-republish";
  case AdoptFault::HoldOff: return "hold-off";
  case AdoptFault::WarmOff: return "warm-off";
  case AdoptFault::ReloadOff: return "reload-off";
  case AdoptFault::ReloadSkipVerify: return "reload-skip-verify";
  case AdoptFault::SkipHtrRestore: return "skip-htr-restore";
  case AdoptFault::None: return "none";
  case AdoptFault::NoResources: return "no-resources";
  case AdoptFault::AtlasFromDummy: return "atlas-from-dummy";
  case AdoptFault::ClaimCurrent: return "claim-current";
  case AdoptFault::NoIncludePath: return "no-include-path";
  case AdoptFault::NoParticles: return "no-particles";
  case AdoptFault::RegistryOff: return "registry-off";
  case AdoptFault::RegistryKeepFreed: return "registry-keep-freed";
  case AdoptFault::RegistryMmStride: return "registry-mm-stride";
  case AdoptFault::RegistrySkipParams: return "registry-skip-params";
  case AdoptFault::RegistryDropBinding: return "registry-drop-binding";
  case AdoptFault::RegistrySkipParticles: return "registry-skip-particles";
  case AdoptFault::RegistryQueueDrop: return "registry-queue-drop";
  }
  return "none";
}

bool holds_dropped_by_fault() {
  return fault() == AdoptFault::HoldOff || fault() == AdoptFault::HoldOffSkipRepublish;
}

void adopt_resources_begin(AdoptFault f, bool dummy_host) {
#ifndef GRC_ADOPT_TEST
  if (!dummy_host) canvas_texture_readback_requires_2d();  // Main thread, before reference admission.
#endif
  stage_end();
  adopt_emitters_reset();
  queue_reset();
  RidMap<std::unique_ptr<RefSlot>> dropped;
  RidMap<WarmEntry> dropped_warm;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  std::swap(dropped_warm, g_warm);
  warm_reset_locked();
  warm_counters().reset();
  g_warm_stats.fault = adopt_fault_name(f);
  std::swap(dropped, g_reload_sources);
  g_texture_proofs.clear();
  g_canvas_resource_rids.clear();
  g_texture_draw_items.clear();
  g_res_stats = AdoptResourceStats();
  if (engine_profile().legacy_scene_api) g_res_stats.census_listing_mode = "census-unavailable";
  g_reload_stats = ReloadStats();
  g_reload_stats.fault = adopt_fault_name(f);
  g_reload_entries.clear();
  g_reload_entries_dropped = 0;
  g_refusal_records.clear();
  g_refusal_records.reserve(kRefusalRecordCap);
  g_refusal_records_dropped = 0;
  g_refusal_counts = RefusalCounts();
  g_refused_textures.store(0, std::memory_order_release);
  g_refused.clear();  // LAR6: every family's refusals, PM7's emitters and process materials too
  g_census.fonts_validated = false;
  g_census.built_this_arm = false;
  g_res_main = std::this_thread::get_id();
  g_res_fault.store(static_cast<int>(f), std::memory_order_release);
  g_res_dummy_host.store(dummy_host, std::memory_order_relaxed);
  g_res_active.store(true, std::memory_order_seq_cst);
}

WarmStats adopt_warm_at_arm(std::uint64_t arm_t0_ns, const std::string &workers) {
  const auto t0 = warm_now_ns();
  WarmStats stats;
  stats.fault = adopt_fault_name(fault());
  stats.workers = workers;
  if (holds_dropped_by_fault())
    stats.hold_dropped_fault = registry_holds_drop_all(HoldDrop::Fault);
  const auto holds = registry_hold_stats();
  stats.held_at_arm = holds.live.entries;
  stats.held_bytes_at_arm = holds.live.bytes;
  if (fault() == AdoptFault::WarmOff) stats.skipped = "fault-warm-off";
  else if (fault() == AdoptFault::NoResources) stats.skipped = "fault-no-resources";
  else if (fault() == AdoptFault::RegistryKeepFreed) stats.skipped = "fault-registry-keep-freed";
  else if (fault() == AdoptFault::RegistryOff || !registry_on()) stats.skipped = "no-registry";
  else if (!adopt_binds_ready(nullptr)) stats.skipped = "binds";
  if (!stats.skipped.empty()) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_warm_stats = stats;
    return stats;
  }
  void *server = singleton_object("RenderingServer");
  std::vector<RegistryTextureRecord> records;
  registry_textures(&records);
  std::unordered_map<std::uint64_t, std::string> compressed;
  bool warm_census = false;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_warm_census_at_warm = g_census.built;
    stats.census_at_warm = g_census.built;
    if (g_census.built) compressed = g_census.compressed;
    warm_census = g_census.built_this_arm;
  }
  const auto prepare = [&](WarmSource source, void *image, WarmBody *body) {
    hooks_warm_texture(image, body);
    if (body->job) ++stats.jobs;
    else ++stats.sync_coded;
    if (body->copy.status != "ok") ++stats.not_ok;
    ++stats.queued;
    if (source == WarmSource::Reload) {
      ++stats.from_reload;
      stats.from_reload_bytes += std::max<std::int64_t>(body->source_data_bytes, 0);
    } else if (source == WarmSource::Hold) ++stats.from_hold;
    else if (source == WarmSource::Registry) ++stats.from_registry;
    else ++stats.from_cache;
  };
  for (const auto &rec : records) {
    WarmClassInput input;
    input.registered = true;
    input.texture2d = rec.kind == RegistryKind::Texture2d;
    input.updated = rec.updated;
    input.held = rec.held;
    input.released = rec.released;
    input.census_built = stats.census_at_warm;
    input.census_compressed = compressed.count(rec.rid) != 0;
    input.mirror_known = mirror_instance().knows_texture(rec.rid);
    input.refused = is_refused(rec.rid);
    {
      std::lock_guard<std::mutex> lock(g_res_mutex);
      input.has_reload_source = g_reload_sources.count(rec.rid) != 0;
    }
    input.reload_off = fault() == AdoptFault::ReloadOff;
    if (input.texture2d) ++stats.scanned.registered_2d;
    WarmSource source;
    switch (warm_class(input, &source)) {
      case WarmSkip::MirrorKnown: ++stats.scanned.mirror_known; continue;
      case WarmSkip::Refused: ++stats.scanned.refused; continue;
      case WarmSkip::NotTexture2d: ++stats.skipped_by.not_texture2d; continue;
      case WarmSkip::Released: ++stats.skipped_by.released; continue;
      case WarmSkip::Updated: ++stats.skipped_by.updated; continue;
      case WarmSkip::None: break;
    }
    WarmBody body;
    RegistryHoldRef hold;
    {
      RefSlot image;
      std::unique_ptr<RefSlot> reload_source;
      if (source == WarmSource::Hold) {
        if (!registry_hold(rec.rid, &hold)) { ++stats.skipped_by.no_image; continue; }
      } else if (source == WarmSource::Reload) {
        std::lock_guard<std::mutex> lock(g_res_mutex);
        const auto it = g_reload_sources.find(rec.rid);
        if (it != g_reload_sources.end()) {
          reload_source = std::move(it->second);
          g_reload_sources.erase(it);
        }
      } else if (source == WarmSource::Registry && gl_texture_readback() &&
                 registry_texture_storage_unproven(rec.rid)) {
        // The record's storage was replaced from an unregistered source; the getter would size a
        // one-layer buffer for it. The lazy reference refuses it as not-2d-unproven.
        ++stats.skipped_by.unproven;
        continue;
      } else if (server) {
        const GDExtensionConstTypePtr args[1] = {&rec.rid};
        ptrcall(kRsTexture2dGet, server, args, &image.slot);
      }
      void *object = source == WarmSource::Hold ? const_cast<void *>(hold.image.get()) :
          reload_source ? reload_source->object() : image.object();
      if (!object) { ++stats.skipped_by.no_image; continue; }
      if (source != WarmSource::Hold && source != WarmSource::Reload && !input.reload_off && rec.facts.known &&
          evicted_signature(reload_shape(shape_of(object)), rec.facts)) {
        ++stats.skipped_by.evicted;
        continue;
      }
      prepare(source, object, &body);
    }
    {
      std::lock_guard<std::mutex> lock(g_res_mutex);
      warm_put_locked(rec.rid, {source, rec.updated, std::move(body), hold.rec.seq});
    }
  }
  // Cached textures can predate the registry. Only a census built or refreshed this arm
  // queues unregistered textures; rendered re-arms retain it for lookups alone.
  void *loader = singleton_object("ResourceLoader");
  StringName ctex_name("CompressedTexture2D");
  void *ctex_tag = g_iface.classdb_get_class_tag(ctex_name.ptr());
  for (const auto &cached : compressed) {
    if (!warm_census || !loader || !ctex_tag) break;
    const auto rid = cached.first;
    if (registry_lookup(rid, nullptr) || mirror_instance().knows_texture(rid) || is_refused(rid)) continue;
    {
      std::lock_guard<std::mutex> lock(g_res_mutex);
      if (g_reload_sources.count(rid) || g_warm.count(rid)) continue;
    }
    ++stats.scanned.census_unregistered;
    OwnedString path(cached.second);
    const GDExtensionConstTypePtr cached_args[] = {path.data};
    RefSlot res;
    cached_ref(loader, cached_args, &res.slot);
    void *obj = res.object();
    if (!obj || !g_iface.object_cast_to(obj, ctex_tag) || get_rid(kResourceGetRid, obj) != rid) {
      ++stats.skipped_by.no_image;
      continue;
    }
    WarmBody body;
    {
      RefSlot image;
      if (server) {
        const GDExtensionConstTypePtr args[] = {&rid};
        ptrcall(kRsTexture2dGet, server, args, &image.slot);
      }
      if (!image.object()) { ++stats.skipped_by.no_image; continue; }
      const Shape shape = reload_shape(shape_of(image.object()));
      if (shape.width == 1 && shape.height == 1 && shape.format == 0 && !shape.mipmaps) {
        ++stats.skipped_by.evicted;
        continue;
      }
      prepare(WarmSource::Cache, image.object(), &body);
    }
    std::lock_guard<std::mutex> lock(g_res_mutex);
    warm_put_locked(rid, {WarmSource::Cache, false, std::move(body)});
  }
  RidMap<std::unique_ptr<RefSlot>> residual;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    std::swap(residual, g_reload_sources);
  }
  std::vector<std::uint64_t> residual_rids;
  residual.for_each([&](const auto &entry) { residual_rids.push_back(entry.first); });
  for (const auto rid : residual_rids) {
    auto image = std::move(residual.find(rid)->second);
    residual.erase(rid);
    WarmBody body;
    prepare(WarmSource::Reload, image->object(), &body);
    image.reset();
    std::lock_guard<std::mutex> lock(g_res_mutex);
    warm_put_locked(rid, {WarmSource::Reload, false, std::move(body)});
  }
  const auto end = warm_now_ns();
  std::lock_guard<std::mutex> lock(g_res_mutex);
  stats.reload_sources_left = g_reload_sources.size();
  stats.reload_us = g_reload_stats.reload_us;
  stats.census_us = g_reload_stats.census_us;
  stats.warm_queue_us = (end - t0) / 1000;
  stats.arm_to_warm_queued_ms = (end - arm_t0_ns) / 1e6;
  // Frees can classify entries already inserted while the pass prepares its next body.
  stats.cancelled_freed = g_warm_stats.cancelled_freed;
  stats.discarded_freed = g_warm_stats.discarded_freed;
  stats.discarded_superseded = g_warm_stats.discarded_superseded;
  g_warm_stats = stats;
  g_warm_jobs = stats.jobs;
  g_warm_pass_end_ns = end;
  g_warm_arm_t0_ns = arm_t0_ns;
  g_warm_pass_done = true;
  if (g_warm_jobs == 0) {
    g_warm_stats.warm_complete = true;
    g_warm_stats.arm_to_warm_complete_ms = stats.arm_to_warm_queued_ms;
    g_warm_stats.warm_cache_bytes = warm_bytes_locked();
    g_warm_complete_noted = true;
  }
  warm_snapshot_locked();
  return g_warm_stats;
}

bool adopt_warm_poll() {
  if (!g_warm_pass_done || g_warm_complete_noted) return false;
  auto &c = warm_counters();
  if (c.done.load(std::memory_order_acquire) + c.cancelled.load(std::memory_order_acquire) != g_warm_jobs)
    return false;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_warm_complete_noted = true;
  g_warm_stats.warm_complete = true;
  g_warm_stats.arm_to_warm_complete_ms =
      (std::max(c.last_finish_ns.load(std::memory_order_relaxed), g_warm_pass_end_ns) - g_warm_arm_t0_ns) / 1e6;
  g_warm_stats.warm_cache_bytes = warm_bytes_locked();
  return true;
}

void adopt_warm_hint_sources(WarmHintCursor *cursor, std::vector<WarmHint> *out) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  // An entry not offered yet can become a source only by being inserted or by its worker settling.
  // One that was erased (adopted, freed or replaced) is a source again only once inserted again.
  std::vector<std::uint64_t> unsettled;
  const auto consider = [&](std::uint64_t rid, const WarmEntry &entry) {
    ++cursor->examined;
    if (cursor->offered.count(rid) != 0) return;
    const WarmBody &body = entry.body;
    if (body.job != nullptr && (!body.job->done() || body.job->mispredict())) {
      unsettled.push_back(rid);
      return;
    }
    WarmHint hint;
    hint.rid = rid;
    hint.copy = body.copy;
    if (body.job != nullptr) {
      body.job->fill(&hint.copy);
      hint.body = body.job->bytes();
    } else {
      hint.body = body.bytes;
    }
    cursor->offered.insert(rid);
    if (hint.copy.status != "ok" || hint.body == nullptr) return;
    out->push_back(std::move(hint));
  };
  if (cursor->insertions != g_warm_insertions) {
    cursor->insertions = g_warm_insertions;
    g_warm.for_each([&](const auto &entry) { consider(entry.first, entry.second); });
  } else {
    for (const std::uint64_t rid : cursor->pending) {
      const auto it = g_warm.find(rid);
      if (it != g_warm.end()) consider(rid, it->second);
    }
  }
  cursor->pending.swap(unsettled);
}

bool adopt_warm_alive(std::uint64_t rid) {
  RegistryKind kind = RegistryKind::Texture2d;
  bool updated = true;
  const bool registered = registry_on() && registry_lookup(rid, &kind, &updated);
  std::lock_guard<std::mutex> lock(g_res_mutex);
  const auto it = g_warm.find(rid);
  if (it == g_warm.end()) return false;
  return !warm_stale(it->second.updated_at_warm, registered, updated);
}

void adopt_warm_cancel() {
  std::vector<std::shared_ptr<WarmTaskBase>> cancelled;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_warm.for_each([&](const auto &entry) {
      const auto &task = entry.second.body.task;
      if (task && task->claim.cancel()) {
        ++g_warm_stats.cancelled_disarm;
        cancelled.push_back(task);
      }
    });
  }
  for (const auto &task : cancelled) task->drop_source();
}

WarmStats adopt_warm_finish() {
  RidMap<WarmEntry> dropped;
  WarmStats stats;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    if (!g_warm_stats.warm_complete) g_warm_stats.warm_cache_bytes = warm_bytes_locked();
    g_warm.for_each([&](const auto &entry) {
      if (mirror_instance().knows_texture(entry.first)) ++g_warm_stats.discarded_superseded;
      else ++g_warm_stats.dropped_unreferenced;
      if (entry.second.source == WarmSource::Reload) ++g_reload_stats.dropped_unreferenced;
    });
    std::swap(dropped, g_warm);
    g_warm_stats.textures = {g_res_stats.textures, g_res_stats.textures_current,
        g_res_stats.textures_creation, g_res_stats.textures_refused, g_res_stats.refused_no_image,
        g_refusal_counts.recovered};
    g_warm_stats.final = true;
    warm_snapshot_locked();
    stats = g_warm_stats;
  }
  return stats;
}

WarmStats adopt_warm_stats() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  warm_snapshot_locked();
  return g_warm_stats;
}
#if SCENEWIRE_DEV_PATHS
std::string adopt_warm_json(std::uint64_t arm_index, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_warm_stats.arm_index = arm_index;
  g_warm_stats.frame = frame;
  warm_snapshot_locked();
  return warm_json(g_warm_stats);
}
#endif
std::size_t adopt_warm_entries_held() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return g_warm.size();
}
std::uint64_t adopt_warm_cache_bytes() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return warm_bytes_locked();
}

ReloadStats adopt_reload_at_arm() {
  const auto t0 = now_ns();
  if (!g_res_dummy_host.load(std::memory_order_relaxed) || fault() == AdoptFault::ReloadOff) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_reload_stats.skipped = fault() == AdoptFault::ReloadOff ? "fault-reload-off" : "not-dummy-host";
    return g_reload_stats;
  }
  const bool binds = reload_binds_ready();
  void *server = adopt_binds_ready(nullptr) ? singleton_object("RenderingServer") : nullptr;
  auto creation_shape = [server](std::uint64_t rid) {
    RefSlot image;
    if (server) {
      const GDExtensionConstTypePtr args[] = {&rid};
      ptrcall(kRsTexture2dGet, server, args, &image.slot);
    }
    return reload_shape(shape_of(image.object()));
  };
  std::vector<RegistryTextureRecord> records;
  registry_textures(&records);
  for (const auto &rec : records) {
    if (rec.kind != RegistryKind::Texture2d ||
        (rec.facts.known ? !release_tier(rec.facts.format) : !rec.released) ||
        mirror_instance().knows_texture(rec.rid) || is_refused(rec.rid)) continue;
    ++g_reload_stats.scanned.registered_vram;
    ReloadEntry e;
    e.rid = rec.rid;
    e.record = {rec.facts.width, rec.facts.height, rec.facts.format, rec.facts.mipmaps};
    if (rec.released) {
      e.cause = ReloadCause::Released;
      ++g_reload_stats.candidates.released;
    } else {
      if (!server || !evicted_signature(creation_shape(rec.rid), rec.facts)) continue;
      e.cause = ReloadCause::Evicted;
      ++g_reload_stats.candidates.evicted;
    }
    if (rec.path) e.path = utf8_of(rec.path.get());
    if (!binds) reload_refuse(std::move(e), ReloadRefusal::Failed, "binds");
    else if (rec.edited) reload_refuse(std::move(e), ReloadRefusal::UnsafeEdited, {});
    else if (!reload_path_valid(e.path)) reload_refuse(std::move(e), ReloadRefusal::NoPath, {});
    else if (!rec.facts.known) reload_refuse(std::move(e), ReloadRefusal::Mismatch, "no-facts");
    else reload_one(std::move(e), rec.path.get(), true, true);
  }
  // The cache is bounded by the census. Re-fetch each resource rather than trusting an old RID.
  std::unordered_map<std::uint64_t, std::string> compressed;
  if (adopt_binds_ready(nullptr)) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    if (!g_census.built) build_census();
    else {
      revalidate_census_textures();
      // Dummy-host reload refreshes the retained census for this arm's eager warm.
      g_census.built_this_arm = true;
    }
    compressed = g_census.compressed;
    g_reload_stats.census_us = g_res_stats.census_ns / 1000;
  }
  void *loader = adopt_binds_ready(nullptr) ? singleton_object("ResourceLoader") : nullptr;
  StringName ctex_name("CompressedTexture2D");
  void *ctex_tag = g_iface.classdb_get_class_tag(ctex_name.ptr());
  const bool residual_binds = g_reload_bind[kReloadWidth] && g_reload_bind[kReloadHeight];
  g_reload_stats.scanned.census_compressed = compressed.size();
  for (const auto &cached : compressed) {
    const auto rid = cached.first;
    if (registry_lookup(rid, nullptr) || mirror_instance().knows_texture(rid) || is_refused(rid) ||
        !loader || !ctex_tag || !residual_binds) continue;
    OwnedString path(cached.second);
    const GDExtensionConstTypePtr args[] = {path.data};
    RefSlot res;
    cached_ref(loader, args, &res.slot);
    void *obj = res.object();
    if (!obj || !g_iface.object_cast_to(obj, ctex_tag) || get_rid(kResourceGetRid, obj) != rid) continue;
    Shape expected;
    g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadWidth], obj, nullptr, &expected.width);
    g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadHeight], obj, nullptr, &expected.height);
    if (expected.width == 1 && expected.height == 1) continue;
    const Shape dummy = creation_shape(rid);
    if (dummy.width != 1 || dummy.height != 1 || dummy.format != 0 || dummy.mipmaps) continue;
    ++g_reload_stats.candidates.residual;
    ReloadEntry e;
    e.rid = rid;
    e.cause = ReloadCause::Residual;
    e.record = expected;  // The resource exposes dimensions only; the loaded image supplies format.
    if (!binds) {
      reload_refuse(std::move(e), ReloadRefusal::Failed, "binds");
      continue;
    }
    Builtin load_path(GDEXTENSION_VARIANT_TYPE_STRING);
    g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadLoadPath], obj, nullptr, load_path.ptr());
    e.path = utf8_of(load_path.ptr());
    if (e.path.size() < 5 || e.path.compare(e.path.size() - 5, 5, ".ctex") != 0)
      reload_refuse(std::move(e), ReloadRefusal::EvictedUnverifiable, {});
    else reload_one(std::move(e), load_path.ptr(), false, false);
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_reload_stats.reload_us = (now_ns() - t0) / 1000;
  return g_reload_stats;
}

EvictDrainResult adopt_evict_drain(std::size_t max, std::uint64_t frame) {
  const auto t0 = now_ns();
  auto &stats = evict_stats();
  std::vector<EvictEntry> batch;
  evict_queue().take(max, &batch);
  EvictDrainResult result;
  result.examined = batch.size();
  const auto skip = [&stats](EvictSkip why, std::size_t count = 1) {
    stats.skipped[static_cast<std::size_t>(why)] += count;
  };
  const auto finish = [&]() {
    stats.examined += batch.size();
    ++stats.drains;
    result.us = (now_ns() - t0) / 1000;
    stats.drain_us_total += result.us;
    stats.drain_us_max = std::max(stats.drain_us_max, result.us);
    stats.queue = evict_queue().counts();
    return result;
  };
  if (!reload_binds_ready()) {
    stats.skipped[static_cast<std::size_t>(EvictSkip::NoImage)] += batch.size();
    return finish();
  }
  struct Candidate {
    EvictEntry entry;
    std::unique_ptr<RefSlot> image;
    void *object;
    RegistryTextureRecord record;
    std::int64_t data_bytes;
    bool armed;
    std::string path;
    std::size_t notifications = 1;
  };
  std::vector<Candidate> candidates;
  std::map<std::uint64_t, std::size_t> candidate_by_rid;
  void *server = singleton_object("RenderingServer");
  for (const auto &e : batch) {
    // Repeated notifications share one shrink and its eventual outcome.
    const auto duplicate = candidate_by_rid.find(e.rid);
    if (duplicate != candidate_by_rid.end()) {
      ++candidates[duplicate->second].notifications;
      continue;
    }
    RegistryTextureRecord rec;
    const bool registered = registry_texture(e.rid, &rec);
    const std::string path = rec.path ? utf8_of(rec.path.get()) : std::string();
    const bool streaming = mirror_enabled();
    const bool known = streaming && mirror_instance().knows_texture(e.rid);
    const auto record_decision = evict_record_decision({
        registered, rec.kind == RegistryKind::Texture2d, rec.released, rec.facts.known,
        rec.facts.format, rec.edited, reload_path_valid(path), streaming, known});
    if (record_decision != EvictSkip::None) {
      if (record_decision == EvictSkip::ArmedUnheld) evict_queue().park(e);
      skip(record_decision);
      continue;
    }
    auto image = std::make_unique<RefSlot>();
    const GDExtensionConstTypePtr args[] = {&e.rid};
    if (server) ptrcall(kRsTexture2dGet, server, args, &image->slot);
    void *obj = image->object();
    const auto shape = shape_of(obj);
    std::int64_t data_bytes = shape.pixels.size;
    if (obj && !g_iface.image_get_data)
      g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadDataSize], obj, nullptr, &data_bytes);
    const auto image_decision = evict_image_decision({
        obj != nullptr, shape.width, shape.height, shape.format, shape.mipmaps, data_bytes,
        rec.facts.width, rec.facts.height, rec.facts.format, rec.facts.mipmaps});
    if (image_decision != EvictSkip::None) { skip(image_decision); continue; }
    candidate_by_rid.emplace(e.rid, candidates.size());
    candidates.push_back({e, std::move(image), obj, std::move(rec), data_bytes, streaming, path});
  }
  if (!candidates.empty()) {
    Builtin bytes(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
    const std::int64_t one = 1, format = 0;
    const std::uint8_t mipmaps = 0;
    const GDExtensionConstTypePtr resize_args[] = {&one};
    std::int64_t error = 0;
    g_reload_bytes_resize(bytes.ptr(), resize_args, &error, 1);
    auto *dest = error == 0 ? g_reload_bytes_index(bytes.ptr(), 0) : nullptr;
    if (!dest) {
      for (const auto &c : candidates) skip(EvictSkip::ShrinkFailed, c.notifications);
      candidates.clear();
      return finish();
    }
    *dest = 0;
    const GDExtensionConstTypePtr set_args[] = {&one, &one, &mipmaps, &format, bytes.ptr()};
    // Only the in-place shrinks run between the RSS reads; all candidates and bytes are ready.
    const auto before = stats.rss_test ? anon_reading().bytes : -1;
    for (const auto &c : candidates) {
      g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadSetData], c.object, set_args, nullptr);
    }
    const auto after = stats.rss_test ? anon_reading().bytes : -1;
    if (stats.rss_test) {
      ++stats.rss_batches;
      if (before >= 0 && after >= 0 && before > after)
        stats.rss_freed_bytes += static_cast<std::uint64_t>(before - after);
    }
    for (const auto &c : candidates) {
      const auto shape = shape_of(c.object);
      if (shape.width != 1 || shape.height != 1 || shape.format != 0 || shape.mipmaps) {
        skip(EvictSkip::ShrinkFailed, c.notifications); continue;
      }
      if (!registry_texture_set_released(c.entry.rid, true)) {
        skip(EvictSkip::FreedDuring, c.notifications); continue;
      }
      skip(EvictSkip::AlreadyReleased, c.notifications - 1);
      ++result.released;
      ++stats.released;
      stats.released_bytes += c.data_bytes;
      stats.released_armed += c.armed;
      stats.lifetime_frames_max = std::max(stats.lifetime_frames_max, frame - c.entry.frame);
      if (stats.rss_test) stats.rss_measured_bytes += c.data_bytes;
      if (stats.releases.size() < kEvictReleaseRecordCap) {
        const auto &f = c.record.facts;
        stats.releases.push_back({c.entry.rid, frame, c.entry.frame, f.format, f.width, f.height,
                                  c.data_bytes, f.mipmaps, c.armed, c.path});
      } else ++stats.releases_dropped;
    }
  }
  // Drop the image and path references before accounting the drain's whole cost.
  candidates.clear();
  return finish();
}

HtrRestoreStats adopt_htr_restore(AdoptFault f, bool root_finalized) {
  HtrRestoreStats stats;
  if (!registry_on()) { stats.skipped = "registry-off"; return stats; }
  std::vector<RegistryTextureRecord> records;
  registry_textures(&records);
  std::vector<RegistryTextureRecord> candidates;
  for (auto &record : records) {
    if (!record.released || !record.facts.known) continue;
    // Shutdown must not even decode a held engine String.
    if (!root_finalized && record.path && reload_path_valid(decode_string(record.path.get()))) continue;
    candidates.push_back(std::move(record));
  }
  stats.candidates = candidates.size();
  if (root_finalized) { stats.skipped_shutdown = stats.candidates; return stats; }
  if (f == AdoptFault::SkipHtrRestore) { stats.skipped_fault = stats.candidates; return stats; }
  if (!g_res_dummy_host.load(std::memory_order_relaxed)) {
    stats.skipped = "not-dummy-host"; return stats;
  }
  if (candidates.empty()) return stats;
  if (!reload_binds_ready()) { stats.unavailable = stats.candidates; return stats; }
  void *server = singleton_object("RenderingServer");
  for (const auto &record : candidates) {
    PayloadPtr body;
    if (!mirror_instance().texture_source_body(record.rid, record.facts.format, &body)) {
      ++stats.unavailable; continue;
    }
    const auto identity = identity_of(body, InflateSite::Restore);
    Grt1View view;
    const Shape expected{record.facts.width, record.facts.height, record.facts.format, record.facts.mipmaps};
    if (!identity || !parse_grt1(identity->data(), identity->size(), &view) ||
        !reload_verify(view.shape, expected, true)) {
      ++stats.mismatch; continue;
    }
    RefSlot image;
    const GDExtensionConstTypePtr get_args[] = {&record.rid};
    if (server) ptrcall(kRsTexture2dGet, server, get_args, &image.slot);
    if (!image.object()) { ++stats.unavailable; continue; }
    const Shape current = reload_shape(shape_of(image.object()));
    if (current.width != 1 || current.height != 1 || current.format != 0 || current.mipmaps) {
      ++stats.not_placeholder; continue;
    }
    Builtin bytes(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
    const int64_t size = static_cast<int64_t>(view.data_length);
    const GDExtensionConstTypePtr resize_args[] = {&size};
    int64_t error = 0;
    g_reload_bytes_resize(bytes.ptr(), resize_args, &error, 1);
    auto *dest = error == 0 ? g_reload_bytes_index(bytes.ptr(), 0) : nullptr;
    if (!dest) { ++stats.unavailable; continue; }
    std::memcpy(dest, identity->data() + view.data_offset, view.data_length);
    const uint8_t mipmaps = expected.mipmaps;
    const GDExtensionConstTypePtr set_args[] = {
        &expected.width, &expected.height, &mipmaps, &expected.format, bytes.ptr()};
    g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadSetData], image.object(), set_args, nullptr);
    if (!reload_verify(reload_shape(shape_of(image.object())), expected, true)) {
      ++stats.mismatch; continue;
    }
    registry_texture_set_released(record.rid, false);
    ++stats.restored;
  }
  return stats;
}

ReloadStats adopt_reload_finish() {
  RidMap<std::unique_ptr<RefSlot>> dropped;
  ReloadStats stats;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_reload_stats.dropped_unreferenced += g_reload_sources.size();
    std::swap(dropped, g_reload_sources);
    g_reload_stats.final = true;
    g_reload_stats.sources_balanced = g_reload_sources.empty() &&
        g_reload_stats.reloaded == g_reload_stats.adopted_from_reload +
            g_reload_stats.dropped_unreferenced + g_reload_stats.dropped_freed + g_reload_stats.dropped_stale;
    stats = g_reload_stats;
  }
  return stats;
}

std::size_t adopt_reload_sources_held() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return g_reload_sources.size();
}

#if SCENEWIRE_DEV_PATHS
std::string adopt_reload_json(std::uint64_t arm_index, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_reload_stats.arm_index = arm_index;
  g_reload_stats.frame = frame;
  return reload_json(g_reload_stats, g_reload_entries, g_reload_entries_dropped);
}
#endif

void node_map_disconnect();  // G8m, below

void adopt_resources_end() {
  // Pairs with post-increment admission reads and inflight_ready's seq_cst counter poll.
  g_res_active.store(false, std::memory_order_seq_cst);
  g_vp_live.store(false, std::memory_order_seq_cst);
  g_node_route_live.store(false, std::memory_order_seq_cst);  // VS2: the node route ends with the stream
  stage_end();
  node_map_disconnect();  // G8m: the SceneTree.node_added callable leaves with the stream
}

bool adopt_resources_active() {
  return g_res_active.load(std::memory_order_seq_cst) && !hooks_offmain_standby();
}

void adopt_stage_begin(std::uint64_t budget_us, std::uint64_t arm_ns,
                       std::uint64_t (*clock)()) {
  stage_end();
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  g_stage_stats = AdoptStageStats();
  g_stage_stats.budget_us = budget_us;
  g_stage_clock = clock;
  g_stage_arm_ns = arm_ns;
  g_stage_first_drain = true;
  g_stage_on = true;
}

bool adopt_stage_holds_publish() {
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  return g_stage_on && (!g_stage_pending.empty() || g_census_wanted.load(std::memory_order_relaxed));
}

void adopt_stage_published() {
  const auto now = stage_now();
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  if (!g_stage_on || g_stage_first_drain || !g_stage_pending.empty() ||
      g_census_wanted.load(std::memory_order_relaxed)) return;
  g_stage_stats.arm_to_first_publish_us = (now - g_stage_arm_ns) / 1000;
  g_stage_on = false;  // subsequent first references retain synchronous steady-state adoption
}

AdoptStageStats adopt_stage_stats() {
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  auto stats = g_stage_stats;
  stats.pending = g_stage_pending.size();
  return stats;
}

AdoptResourceStats adopt_resource_stats() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  AdoptResourceStats out = g_res_stats;
  out.refused_live = static_cast<std::uint32_t>(g_refused.size());
  return out;
}

namespace {
// materialize()'s main-thread handlers (LAR6): the gates every family shares (a null RID, adoption
// inactive or faulted off, the mirror off), a known RID, a refused RID and the off-main queue are
// materialize's; these hold what each family adds.
void ref_texture(std::uint64_t rid, TextureProof proof = TextureProof::Unknown) {
  t_res_inside = true;
  materialize_texture(rid, proof);
  t_res_inside = false;
}

void ref_mesh(std::uint64_t rid) {
  t_res_inside = true;
  adopt_mesh_locked_out(rid);
  t_res_inside = false;
}

bool materialize_material(std::uint64_t rid, bool at_arm) {
  if (rid == 0) {
    return false;
  }
  if (mirror_instance().knows_material(rid)) {
    return true;
  }
  rs::RegistryMaterial reg;
  return rs::registry_on() && rs::registry_material(rid, &reg) &&
         adopt_material_registered(rid, reg, at_arm);
}
}  // namespace

// G8m: adoption's end. TAG1: the connection stays while TAG still holds the map.
void node_map_disconnect() {
  if (!g_tag_active.load(std::memory_order_seq_cst)) {
    node_map_disconnect_now();
  }
}

namespace {
// materialize()'s RefKind::ProcessMaterial (LAR5's reference site), any thread: registry-only.
bool ref_process_material(std::uint64_t rid) {
  if (t_res_inside || fault() == AdoptFault::NoParticles || !rs::registry_on()) {
    return false;
  }
  Mirror &m = mirror_instance();
  if (!m.particles_options().enabled || m.knows_material(rid) || is_refused(rid)) {
    return false;
  }
  rs::RegistryMaterial reg;
  if (!rs::registry_material(rid, &reg)) {
    return false;  // older than the hooks: the LATE-RES re-link reads it from the node
  }
  // A lean binding needs renderer getters even when its shared shader is already known.
  // Leave it unrefused so materialize queues the reference for the main-thread drain.
  if (reg.readback && !g_res_dummy_host.load(std::memory_order_relaxed) &&
      std::this_thread::get_id() != g_res_main) return false;
  bool tried = false;
  const bool adopted = adopt_ppm_registered(rid, reg, &tried);
  if (tried && !adopted && refuse(rid, Refusal::ProcessMaterial)) {
    std::lock_guard<std::mutex> lock(g_pta_mutex);
    ++g_pta_stats.ppm_refused;
  }
  return adopted;
}

// --- LAR6: the one entry, the off-main queue and the frame drain ------------------------------
//

bool knows(Mirror &m, RefKind ref, std::uint64_t rid) {
  switch (ref) {
  case RefKind::Texture: return m.knows_texture(rid);
  case RefKind::Mesh: return m.knows_mesh(rid);
  case RefKind::Multimesh: return m.knows_multimesh(rid);
  case RefKind::Particles: return m.knows_particles(rid);
  case RefKind::Shader: return m.knows_shader(rid);
  case RefKind::Material:
  case RefKind::ProcessMaterial: return m.knows_material(rid);
  }
  return false;
}
}  // namespace

bool materialize_texture_replace_source(std::uint64_t rid) {
  bool staged = false;
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    staged = g_stage_on;
    if (staged) {
      g_stage_pending.erase(rid);
      g_stage_queue.erase(std::remove(g_stage_queue.begin(), g_stage_queue.end(), rid),
                          g_stage_queue.end());
    }
  }
  if (!staged) return materialize(rid, RefKind::Texture);
  struct RestoreCurrent {
    std::uint64_t previous = g_stage_current;
    ~RestoreCurrent() { g_stage_current = previous; }
  } restore;
  g_stage_current = rid;
  const bool adopted = materialize(rid, RefKind::Texture);
  if (!stage_pending(rid)) mirror_instance().texture_stage_finished(rid);
  return adopted;
}

bool materialize(std::uint64_t rid, RefKind ref, TextureProof proof, std::uint64_t item,
                 bool track_light_pending) {
  // Admission precedes all per-arm flags; a standby invocation keeps that view when nested.
  if (rid == 0) {
    return false;
  }
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (!g_res_active.load(std::memory_order_seq_cst)) return false;
  if (fault() == AdoptFault::NoResources || !mirror_enabled()) {
    return false;
  }
  std::unique_lock<std::mutex> test_reader;
  if (inflight.counted() && !hooks_test_inflight_delay(&test_reader)) return false;
  Mirror &m = mirror_instance();
  switch (ref) {
  case RefKind::Shader:
    if (materialize_shader(rid)) return true;
    if (std::this_thread::get_id() != g_res_main) queue_offmain(rid, ref);
    return false;
  case RefKind::Material:
    if (materialize_material(rid, false)) return true;
    if (std::this_thread::get_id() != g_res_main) queue_offmain(rid, ref);
    return false;
  case RefKind::ProcessMaterial:
    if (ref_process_material(rid)) return true;
    if (std::this_thread::get_id() != g_res_main) queue_offmain(rid, ref);
    return false;
  case RefKind::Texture:
  case RefKind::Mesh:
  case RefKind::Multimesh:
  case RefKind::Particles:
    break;
  }
  // The getter kinds. A multimesh's adoption calls no hooked method, so it needs no re-entry guard
  // (and must leave it clear for its mesh's read-back); the others are skipped inside an adoption.
  if (ref != RefKind::Multimesh && t_res_inside) {
    return false;
  }
  if (ref == RefKind::Particles &&
      (fault() == AdoptFault::NoParticles || !m.particles_options().enabled)) {
    return false;
  }
  if (knows(m, ref, rid)) {
    return true;
  }
  if (is_refused(rid)) {
    return false;  // refused once this stream: never read back again
  }
  // Only cold, admitted references need proof. Known textures and RD retain their fast paths.
  const bool gl = ref == RefKind::Texture && gl_texture_readback();
  if (gl) remember_texture_proof(rid, proof);
  if (gl && item != 0 && proof == TextureProof::Unknown) remember_draw_item(rid, item);
  if (std::this_thread::get_id() != g_res_main) {
    queue_offmain(rid, ref, track_light_pending);  // drained at the frame boundary, on the main thread
    return false;
  }
  switch (ref) {
  case RefKind::Texture: ref_texture(rid, proof); break;
  case RefKind::Mesh: ref_mesh(rid); break;
  case RefKind::Multimesh: adopt_multimesh_locked_out(rid); break;
  case RefKind::Particles: ref_particles(rid); break;
  default: break;
  }
  return knows(m, ref, rid);
}

namespace {
// The off-main queue's drain (main thread, frame boundary). Each live entry is materialized as its
// reference would have been on the main thread; one freed while queued is skipped.
void drain_offmain() {
  if (!g_queue_nonempty.load(std::memory_order_acquire)) {
    return;
  }
  std::vector<std::pair<std::uint64_t, RefKind>> queue;
  RidMap<std::uint8_t> queued;
  {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    queue.swap(g_queue);
    std::swap(queued, g_queued);
    g_queue_nonempty.store(false, std::memory_order_release);
  }
  if (fault() == AdoptFault::RegistryQueueDrop) {
    queued.for_each([](const auto &entry) {
      if (entry.second == kQueuedLightTexture) mirror_instance().texture_stage_finished(entry.first);
    });
    std::lock_guard<std::mutex> lock(g_res_mutex);  // the sabotage: every queued reference lost
    g_res_stats.offmain_dropped += static_cast<std::uint32_t>(queue.size());
    return;
  }
  Mirror &m = mirror_instance();
  std::uint32_t drained = 0;
  std::uint32_t adopted = 0;
  for (const auto &entry : queue) {
    const auto it = queued.find(entry.first);
    if (it == queued.end() || it->second == 0) {
      continue;  // freed while queued (counted dropped by adopt_resource_freed)
    }
    ++drained;
    if (materialize(entry.first, entry.second) || knows(m, entry.second, entry.first)) {
      ++adopted;
    }
    if (it->second == kQueuedLightTexture && !stage_pending(entry.first))
      m.texture_stage_finished(entry.first);
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_res_stats.offmain_drained += drained;
  g_res_stats.offmain_adopted += adopted;
}

std::optional<std::uint64_t> drain_census_first() {
  if (!g_census_wanted.load(std::memory_order_relaxed)) return std::nullopt;
  std::uint64_t budget = 0;
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    if (!g_stage_on) return std::nullopt;
    budget = g_stage_stats.budget_us;
  }
  const auto start = stage_now();
  adopt_census_step(start + budget * 1000, g_stage_clock);
  return start;
}

void drain_staged_textures(std::optional<std::uint64_t> census_start) {
  std::uint64_t budget = 0;
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    if (!g_stage_on) return;
    if (g_stage_first_drain) g_stage_stats.queue_at_arm = g_stage_pending.size();
    g_stage_first_drain = false;
    if (g_stage_queue.empty() && !census_start) return;
    budget = g_stage_stats.budget_us;
    ++g_stage_stats.frames_to_drain;
  }
  const auto start = census_start ? *census_start : stage_now();
  auto end = stage_now();
  const auto deadline = start + budget * 1000;
  std::size_t attempts = 0;
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    attempts = g_stage_queue.size();
  }
  // Census and texture work share one deadline; do not force a texture after a full slice.
  bool first = true;
  while (attempts-- && (end < deadline || (!census_start && first))) {
    first = false;
    std::uint64_t rid = 0;
    {
      std::lock_guard<std::mutex> lock(g_stage_mutex);
      if (!g_stage_on || g_stage_queue.empty()) break;
      rid = g_stage_queue.front();
      g_stage_queue.pop_front();
      if (g_stage_pending.erase(rid) == 0) continue;  // freed while queued
    }
    const auto before = stage_now();
    g_stage_current = rid;
    ref_texture(rid);
    g_stage_current = 0;
    if (!stage_pending(rid)) mirror_instance().texture_stage_finished(rid);
    end = stage_now();
    {
      std::lock_guard<std::mutex> lock(g_stage_mutex);
      g_stage_stats.max_texture_us = std::max(g_stage_stats.max_texture_us, (end - before) / 1000);
    }
  }  // A texture may exceed the remaining budget, as before.
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  g_stage_stats.max_frame_us = std::max(g_stage_stats.max_frame_us, (end - start) / 1000);
}
}  // namespace

void adopt_frame_drain() {
  std::optional<std::uint64_t> census_start;
  if (adopt_resources_active() && mirror_enabled() && std::this_thread::get_id() == g_res_main)
    census_start = drain_census_first();
  // Gated as the drains always were: lazy adoption active (entry.cpp calls this only for a
  // GRC_ADOPT=arm stream while armed).
  if (g_res_active.load(std::memory_order_acquire) && fault() != AdoptFault::NoResources &&
      mirror_enabled() && std::this_thread::get_id() == g_res_main) {
    drain_offmain();
  }
  adopt_materials_resolve();  // LAR3's material queue
  if (adopt_resources_active() && mirror_enabled() && std::this_thread::get_id() == g_res_main)
    drain_staged_textures(census_start);
  // Recovered particle draws must be visible to process-material keying before publication.
  adopt_particles_resolve();  // LAR4's process-material queue
}

std::uint64_t adopt_resolve_scans() {
  const Mirror &m = mirror_instance();
  return m.material_refs_scans() + m.ppm_scans();
}

EmitterAdoptStats adopt_emitter_stats() {
  std::lock_guard<std::mutex> lock(g_pta_mutex);
  return g_pta_stats;
}

}  // namespace rs
}  // namespace grc
