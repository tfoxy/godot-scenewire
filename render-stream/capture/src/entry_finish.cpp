#include "rs_payload_recipe.h"
#include "rs_texture_memo.h"
#include "rs_platform.h"
#include "rs_texture_preview_producer.h"
#include "rs_detach_release.h"
#include "rs_once_budget.h"

#include <sstream>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <unordered_set>
#include <vector>

#include "audio_driver_probe.h"
#include "audio_driver_sample.h"
#include "rs_audio_assets.h"
#include "calib.h"
#include "calib_live.h"
#include "hooks.h"
#include "iface.h"
#include "report.h"
#include "rs_adopt.h"
#include "rs_canvas_texture_shim.h"
#include "rs_particles_shim.h"
#include "rs_registry.h"
#include "rs_canvas_texture_resolver.h"
#include "rs_gate8_policy.h"
#include "rs_texture_basis.h"
#include "rs_texture_delivery.h"
#if SCENEWIRE_DEV_PATHS
#include "rs_histogram.h"
#endif
#include "rs_carrier_ext.h"
#include "rs_carrier_gd.h"
#include "rs_capture_gd.h"
#include "rs_tweens_host.h"
#include "rs_flipbooks_host.h"
#include "rs_carrier_set.h"
#include "rs_net_module.h"
#include "rs_expose.h"
#include "rs_live.h"
#include "rs2_diff.h"
#include "rs_mirror.h"
#include "rs_payload_rest.h"
#include "rs_publish.h"
#include "rs_resource_log.h"
#include "rs_hints.h"
#include "rs_resource_store.h"
#include "rs_root_query.h"
#include "rs_shader_clock.h"
#include "rs_standby.h"
#include "rs_setting.h"
#include "rs_texture_cache.h"
#include "rs_texture_decode.h"
#include "rs_texture_payload.h"
#include "rs_texture_release.h"
#include "rs_evict.h"
#include "rs_hold.h"
#include "rs_item_meta_host.h"
#include "rs_track_caps.h"
#include "rs_tracks.h"
#include "rs_tracks_gd.h"
#include "rs_ws.h"
#include "vtable.h"
#include "pe_image.h"
#include "rs_identity_event.h"
#include "entry_internal.h"

namespace grc {

namespace entry_impl {

// Closes and drops both file sinks (an open failure before the publisher exists).
void stream_drop_sinks() {
  if (g_stream.full_sink != nullptr) {
    g_stream.full_sink->close();
  }
  if (g_stream.patch_sink != nullptr) {
    g_stream.patch_sink->close();
  }
  g_stream.full_sink.reset();
  g_stream.patch_sink.reset();
}

// Opens one file sink; false (after logging) when the file cannot be created.
bool stream_open_sink(const std::string &path, std::unique_ptr<rs2::FileRecordSink> *out) {
  if (path.empty()) {
    return true;
  }
  *out = std::make_unique<rs2::FileRecordSink>();
  if (!(*out)->open(path)) {
    log_line("stream: cannot open " + path);
    return false;
  }
  return true;
}

}  // namespace entry_impl

namespace {

// The sibling pool (rs_payload_rest.h "Sibling coding"): one thread, started by the first encode
// a request or a whole-body viewer needs, runs one body's encode at a time. A streamed gzip encode
// is a short burst on its own threads (an inflate and default_sibling_threads() deflate threads,
// joined before the next body), so the first body's readers get every core it is given. The
// stream's end drops the queued encodes (their bodies' second-coding readers keep the identity),
// stops the one in flight at its next block and joins it.
constexpr int kSiblingWorkers = 1;

rs::TextureWorkerPool &sibling_pool() {
  static rs::TextureWorkerPool pool("grc-sib");
  return pool;
}

}  // namespace

namespace entry_impl {

void siblings_open() {
  std::lock_guard<std::mutex> lock(g_siblings.m);
  g_siblings.open = true;
  rs::set_sibling_cancel(false);
}

void recipes_open(bool allowed) {
  recipes_close();
  rs::reset_recipe_stats();
  if (allowed) {
    // Ahead of textures not started.
    rs::set_recipe_submit([](std::function<void()> work) {
      return rs::texture_worker_pool().submit_front(std::move(work), false);
    });
  }
  rs::set_recipe_policy(allowed, g_stream.policy.inline_max_bytes);
}

void recipes_close() {
  rs::set_recipe_policy(false);
  rs::set_recipe_submit({});
  rs::texture_memo().stop();
}

// Any thread: the first request for a body's second coding starts its encode from the I/O thread.
// The pool runs the turns in order; rs_payload_rest.h decides which encode each turn runs.
bool sibling_submit(std::function<void()> work) {
  std::lock_guard<std::mutex> lock(g_siblings.m);
  if (!g_siblings.open) {
    return false;
  }
  if (!g_siblings.started) {
    g_siblings.started = sibling_pool().start(kSiblingWorkers, 0);
    if (!g_siblings.started) {
      g_siblings.open = false;
      log_line("stream: the sibling coding pool failed to start (second-coding requests get identity)");
      return false;
    }
  }
  return sibling_pool().submit(std::move(work));
}

// The first half of the close (any thread): no submit from now on, and nothing queued runs. A
// request on the I/O thread may start the pool until this returns, so siblings_started() decides
// whether a join is due only after it.
void siblings_close_begin() {
  {
    std::lock_guard<std::mutex> lock(g_siblings.m);
    g_siblings.open = false;
  }
  rs::set_sibling_cancel(true);  // the encode in flight stops at its next block
  sibling_pool().discard_queued();
}

}  // namespace entry_impl

namespace {

// The second half: joins the encodes in flight (a teardown thread may run it).
void siblings_close_wait() {
  sibling_pool().stop();
  std::lock_guard<std::mutex> lock(g_siblings.m);
  g_siblings.started = false;
}

}  // namespace

namespace entry_impl {

// Writes each sink's end record and closes the recordings. Only the first call
// while the stream is open does anything, so disarm, shutdown and deinitialize
// can all call it.
// G8kw: drains and stops the texture workers (no job may outlive the stream: each holds an engine
// Image), then publishes the newest held snapshot to the file sinks, so an async recording ends on
// the same state as a synchronous one. Runs before anything is closed. Every later texture call
// copies synchronously (the pool refuses work once stopping).
void workers_finish() {
  if (!g_stream.workers_started) {
    return;
  }
  rs::adopt_warm_cancel();
  rs::set_recipe_submit({});  // queued ones are dropped, a request from here on gets 503
  rs::texture_worker_pool().stop();
  g_stream.workers_started = false;
  rs::mirror_instance().set_publish_pending(false);
  hooks_set_texture_workers(rs::TextureWorkerConfig());
  rs::HeldSnapshot last;
  std::string error;
  const bool have = g_stream.holdback.take_newest(&last, &error);
  if (!error.empty()) {
    log_line("stream: " + error);
    if (g_stream.reason.empty()) {
      g_stream.reason = error;
    }
    return;
  }
  if (have && g_stream.publisher != nullptr && g_stream.reason.empty()) {
    if (last.snapshot.once_unprojected || g_stream.once_hold.budget_generation()) {
      if (!rs::prepare_once_budget(last.snapshot, false, error)) {
        g_stream.reason = error;
        return;
      }
      auto retained = g_stream.once_hold.retained();
      g_stream.once_held_bytes = std::max(g_stream.once_held_bytes, std::max(rs::once_retained_bytes(retained), rs::once_published_bytes(last.snapshot)));
      uint64_t bytes = 0;
      const auto *previous = g_stream.publisher->last_published();
      bool fits = rs2::publication_fits(last.snapshot, previous, g_live.hub.get(), g_live.served.get(),
                                       g_stream.budget_bytes, bytes, nullptr, &retained);
      if (!fits && g_stream.once_hold.budget_generation()) {
        rs::retire_once_budget(last.snapshot, g_live.hub.get(), g_live.served.get(), last.frame);
        fits = rs2::publication_fits_after_once(last.snapshot, previous, g_live.hub.get(), g_live.served.get(),
            g_stream.budget_bytes, bytes, g_stream.once_hold.budget_generation(), &retained);
      }
      if (!fits && (!retained.empty() || last.snapshot.once_unprojected)) {
        log_line("stream: once-held resource budget exceeded at stream end");
        fits = rs::restore_once_budget(last.snapshot, g_stream.once_hold, previous, g_live.hub.get(),
                                      g_live.served.get(), g_stream.budget_bytes, last.frame, bytes);
        rs::mirror_instance().once_inputs({}, false);
        rs::mirror_instance().once_changed();
      }
      g_stream.retained_bytes_max = std::max(g_stream.retained_bytes_max, bytes);
      if (!fits) {
        log_line("stream: resource-budget-exceeded at frame " + std::to_string(last.frame) + ": " +
                 std::to_string(bytes) + " > " + std::to_string(g_stream.budget_bytes));
        g_stream.reason = "resource-budget-exceeded: " + std::to_string(bytes) +
                          " bytes retained, the budget is " + std::to_string(g_stream.budget_bytes);
        return;
      }
      last.snapshot.once_unprojected.reset();
    }
    last.snapshot.once_pending.clear();
    last.snapshot.once_pending_maps.clear();
    last.snapshot.once_pending_lights.clear();
    log_line("stream: publishing the held snapshot of frame " + std::to_string(last.frame) +
             " at stream end");
    if (!g_stream.publisher->publish(std::move(last.snapshot), last.frame, last.snapshot_ns)) {
      const std::string why = g_stream.publisher->error();
      g_stream.reason = why.empty() ? std::string("transaction write failed") : why;
    }
  }
}

void texture_prepare_emit(std::int64_t rid, rs::BasisResult result) {
  g_api->queue({"texture_prepare_done", {cap::Value::Object{
      {"rid", rid}, {"status", rs::basis_result_name(result)}}}});
}

// A disarm waits for the encodes on its teardown thread. Start what the last callback did not
// (drain) or drop the queue, then join the pool and abandon what is left.
std::size_t encoders_finish_begin() {
  for (const auto rid : g_stream.basis_prepare_rids) {
    texture_prepare_emit(rid, rs::BasisResult::Cancelled);
  }
  g_stream.basis_prepare_rids.clear();
  if (g_live.previews) g_live.previews->discard_queued();
  siblings_close_begin();  // the sibling pool closes with the encode pool
  if (g_stream.basis_config.drain && g_stream.encoders_started) {
    // G8kf: the prepare step's end. Start what the last callback did not, then wait for every
    // queued encode: each one stores its result in the persisted cache (D8).
    rs::mirror_instance().service_basis(false, false);
    return 0;
  }
  rs::mirror_instance().set_basis_submit(nullptr);
  return rs::texture_encode_pool().discard_queued();
}

void encoders_finish_wait() {
  if (g_live.previews) g_live.previews->stop();
  siblings_close_wait();
  if (g_stream.basis_config.drain && g_stream.encoders_started) {
    rs::texture_encode_pool().drain();
  }
  rs::texture_encode_pool().stop();
}

void encoders_finish_end(std::size_t dropped) {
  if (g_live.previews) {
    const rs::PreviewDemand empty;
    g_live.previews->service_previews(g_state.frames_total, ~std::uint64_t(0),
        [&empty]() -> const rs::PreviewDemand & { return empty; },
        [](rs::PreviewSource &) { return false; },
        [](const rs::PreviewKey &, const rs::TexturePreview &) { return false; },
        &g_live.hub->preview_counters());
    g_live.previews.reset();
  }
  if (g_stream.basis_config.drain && g_stream.encoders_started) {
    log_line(std::string("stream: drained the ") +
             rs::generated_codec_name(g_stream.basis_config.codec) + " encode pool at stream end");
    rs::mirror_instance().set_basis_submit(nullptr);
    dropped = rs::texture_encode_pool().discard_queued();
  }
  for (const rs::BasisJobPtr &job : rs::mirror_instance().basis_jobs()) {
    job->abandon();
  }
  g_stream.encoders_started = false;
  if (dropped != 0) {
    log_line("stream: dropped " + std::to_string(dropped) + " queued " +
             rs::generated_codec_name(g_stream.basis_config.codec) + " encodes at stream end");
  }
}

// G8ku: a lazy encode nobody will publish is dropped at stream end (the pool discards what is
// queued and waits only for the encodes in flight); the mirror forgets its submitter.
void encoders_finish() {
  // The gate closes before the test: a request on the I/O thread may start the pool until then.
  siblings_close_begin();
  if (!g_stream.basis && !siblings_started() && !g_live.previews) {
    return;
  }
  const std::size_t dropped = encoders_finish_begin();
  encoders_finish_wait();
  encoders_finish_end(dropped);
}

}  // namespace entry_impl

namespace {

#if SCENEWIRE_DEV_PATHS
void emit_at_rest() {
  if (!g_state.evidence_ready) {
    return;
  }
  const rs::RestStats st = rs::rest_stats();
  JsonWriter json;
  json.object_begin();
  json.field("coding", std::string(rs::rest_coding_token(g_stream.rest.coding)));
  json.field("fault", std::string(g_stream.rest.keep_identity ? "keep-identity" : ""));
  json.field("texture_workers", rs::texture_workers_name(g_stream.workers));
  json.field("worker_min_bytes", static_cast<int64_t>(g_stream.workers.min_bytes));
  json.field("coded", static_cast<int64_t>(st.coded));
  json.field("not_smaller", static_cast<int64_t>(st.not_smaller));
  json.field("in_bytes", static_cast<int64_t>(st.in_bytes));
  json.field("out_bytes", static_cast<int64_t>(st.out_bytes));
  json.field("code_ns", static_cast<int64_t>(st.code_ns));
  json.field("code_main_thread", static_cast<int64_t>(st.code_main_thread));
  json.key("inflate").object_begin();
  for (std::size_t i = 0; i < static_cast<std::size_t>(rs::InflateSite::kCount); ++i) {
    const rs::RestStats::Inflate &in = st.inflate[i];
    json.key(rs::inflate_site_name(static_cast<rs::InflateSite>(i))).object_begin();
    json.field("count", static_cast<int64_t>(in.count));
    json.field("coded_bytes", static_cast<int64_t>(in.coded_bytes));
    json.field("identity_bytes", static_cast<int64_t>(in.identity_bytes));
    json.field("ns", static_cast<int64_t>(in.ns));
    json.object_end();
  }
  json.object_end();
  json.field("inflate_failed", static_cast<int64_t>(st.inflate_failed));
  // The second coding's bodies (rs_payload_rest.h "Sibling coding").
  json.key("sibling").object_begin();
  json.field("coding", std::string(rs::rest_coding_token(g_stream.rest.sibling)));
  json.field("made", static_cast<int64_t>(st.sibling.made));
  json.field("not_smaller", static_cast<int64_t>(st.sibling.not_smaller));
  json.field("failed", static_cast<int64_t>(st.sibling.failed));
  json.field("dropped", static_cast<int64_t>(st.sibling.dropped));
  json.field("in_bytes", static_cast<int64_t>(st.sibling.in_bytes));
  json.field("out_bytes", static_cast<int64_t>(st.sibling.out_bytes));
  json.field("ns", static_cast<int64_t>(st.sibling.ns));
  json.field("misses", static_cast<int64_t>(st.sibling.misses));
  json.object_end();
  const rs::RecipeStats recipes = rs::recipe_stats();
  json.key("recipes").object_begin();
  json.field("held", static_cast<int64_t>(recipes.held));
  json.field("identity_bytes", static_cast<int64_t>(recipes.identity_bytes));
  json.field("made", static_cast<int64_t>(recipes.made));
  json.field("failed", static_cast<int64_t>(recipes.failed));
  json.field("dropped", static_cast<int64_t>(recipes.dropped));
  json.field("ns", static_cast<int64_t>(recipes.ns));
  json.object_end();
  const rs::TextureMemo::Stats memo = rs::texture_memo().stats();
  json.key("memo").object_begin();
  json.field("entries", static_cast<int64_t>(memo.entries));
  json.field("bytes", static_cast<int64_t>(memo.bytes));
  json.field("hits", static_cast<int64_t>(memo.hits));
  json.field("bytes_skipped", static_cast<int64_t>(memo.bytes_skipped));
  json.field("evicted", static_cast<int64_t>(memo.evicted));
  json.object_end();
  std::unordered_set<const void *> seen_mirror;
  rs::RestCensus mirror;
  rs::mirror_instance().at_rest_census(&mirror, &seen_mirror);
  json.key("mirror");
  census_fields(&json, mirror);
  if (g_live.served != nullptr) {
    std::unordered_set<const void *> seen_served;
    rs::RestCensus served;
    g_live.served->census(&served, &seen_served);
    json.key("served");
    census_fields(&json, served);
    // Mirror and served set together, each body once: a body both hold is held once (shared).
    rs::RestCensus both = mirror;
    g_live.served->census(&both, &seen_mirror);
    json.key("both");
    census_fields(&json, both);
    json.field("served_retained_bytes", static_cast<int64_t>(g_live.served->retained_bytes()));
  } else {
    json.key("served").null();
    json.key("both").null();
    json.key("served_retained_bytes").null();
  }
  json.object_end();
  emit("at-rest.json", json.take());
}
#endif

}  // namespace

namespace entry_impl {

// The main-thread half of a stream's end: the workers and encoders (when the caller has not run
// them yet), the at-rest census, the mirror, adoption, the hook log, item meta's watch and the
// live end records. False when no stream was open. Logs the store before the sinks close it.
bool stream_finish_main(rs2::EndReason reason) {
  if (g_rearm.rigid3d) {
    if (g_live.hub) g_live.hub->set_rigid3d_generation(0);
    g_stream.rigid3d = {};
    g_stream.holdback.clear();
  }
  if (g_stream.status != "open") {
    return false;
  }
  workers_finish();
  encoders_finish();
#if SCENEWIRE_DEV_PATHS
  emit_at_rest();  // TDR: before anything below lets a body go
#endif
  if (rs::adopt_resources_active()) {
    rs::adopt_warm_finish();
#if SCENEWIRE_DEV_PATHS
    emit("warm.json", rs::adopt_warm_json(g_rearm.arm_index, g_state.frames_total));
    emit("refusals.json", rs::adopt_refusals_json(g_rearm.arm_index, g_state.frames_total));
    emit("canvas-texture-resolver.json", rs::canvas_texture_resolver_json());
#endif
  }
  rs::mirror_enable(false);
  if (rs::adopt_resources_active()) {
    rs::adopt_reload_finish();
#if SCENEWIRE_DEV_PATHS
    emit("reload.json", rs::adopt_reload_json(g_rearm.arm_index, g_state.frames_total));
#endif
  }
  rs::adopt_resources_end();  // G8r
  live_drain(g_state.frames_total);  // G2c2: GETs answered so far reach the hook log first
  resources_finish();
  // the disarm undoes every property_list_changed
  // connection and clears the change queue and the sweep (no frame forms a record after this);
  // live_close_and_stop then clears the rest of the union with g_meta, as TAG1 does.
  g_meta.host.v2_off();
  hints_finish();  // the disarm ends every hint (no unhint records needed)
  live_finish(reason, reason == rs2::EndReason::Shutdown);
  if (g_stream.publisher == nullptr) {
    g_stream.status = "closed";
    return true;
  }
  if (g_stream.store != nullptr) {
    log_line("stream: store " + g_stream.store->dir() + " hashes=" +
             std::to_string(g_stream.store->hashes()) + " bytes=" +
             std::to_string(g_stream.store->bytes()) +
             (g_stream.store->corrupted_hash().empty()
                  ? std::string()
                  : " corrupted=" + g_stream.store->corrupted_hash()));
  }
  return true;
}

void stream_sinks_end(rs2::EndReason reason) {
  g_sinks_end = SinksEnd();
  g_sinks_end.ok = g_stream.publisher->finish(reason);
  if (g_stream.store != nullptr) {
    g_stream.store->close();
  }
  if (g_stream.writer != nullptr) {
    g_sinks_end.writer_ok = g_stream.writer->drain(&g_sinks_end.writer_error);
    g_stream.writer->stop();
  }
}

void stream_finish_after_sinks(rs2::EndReason reason) {
  g_stream.status = "closed";
  if (!g_sinks_end.ok && g_stream.reason.empty()) {
    g_stream.reason = "end record write failed";
  }
  if (!g_sinks_end.writer_ok && g_stream.reason.empty()) {
    g_stream.reason = g_sinks_end.writer_error;  // a queued write failed after the last publication
  }
  const auto &once = g_stream.once_hold.counters();
  log_line("stream: once drawings=" + std::to_string(once.drawings) +
           " engaged=" + std::to_string(once.engaged) + " released=" + std::to_string(once.released) +
           " given_up=" + std::to_string(once.given_up) +
           " held_bytes_max=" + std::to_string(g_stream.once_held_bytes));
  log_line("stream: resources retained_bytes_max=" + std::to_string(g_stream.retained_bytes_max) +
           " budget=" + std::to_string(g_stream.budget_bytes));
  if (g_viewports.stream_live) {
    // VS2: the viewport family's account (result.json stream.gate8.viewports carries the same).
    const rs::MirrorStats ms = rs::mirror_stats();
    log_line("viewports: created=" + std::to_string(ms.created) + " adopted=" +
             std::to_string(ms.adopted) + " freed=" + std::to_string(ms.freed) + " proxies=" +
             std::to_string(ms.proxies) + " bound_rid=" + std::to_string(ms.proxies_bound_rid) +
             " bound_adjacency=" + std::to_string(ms.proxies_bound_adjacency) +
             " bound_texture=" + std::to_string(ms.proxies_bound_texture) +
             " bound_node_route=" + std::to_string(ms.proxies_bound_node_route) +
             " proxies_adopted=" + std::to_string(ms.proxies_adopted) +
             " unresolved=" + std::to_string(ms.proxies_unresolved) +
             " unresolved_now=" + std::to_string(ms.unresolved_now) +
             " node_route_tried=" + std::to_string(ms.node_route_tried) +
             " node_route_calls=" + std::to_string(g_viewports.node_route_calls) +
             " node_route_bound=" + std::to_string(g_viewports.node_route_bound) +
             " unknown_viewport_calls=" + std::to_string(ms.unknown_viewport_calls) +
             " renders_3d=" + std::to_string(ms.renders_3d));
  }
  for (const rs2::Encoding encoding : {rs2::Encoding::Full, rs2::Encoding::Patch}) {
    if (!g_stream.publisher->has_sink(encoding)) {
      continue;
    }
    const rs2::EndStats &stats = g_stream.publisher->stats(encoding);
    log_line(std::string("stream: closed (") + rs2::to_wire(reason) +
             ") encoding=" + rs2::to_wire(encoding) + " path=" +
             (encoding == rs2::Encoding::Full ? g_stream.path : g_stream.patch_path) +
             " transactions=" + std::to_string(g_stream.publisher->transactions(encoding)) +
             " bytes_total=" + std::to_string(stats.bytes_total) +
             " max_record_bytes=" + std::to_string(stats.max_record_bytes) +
             " encode_ns_total=" + std::to_string(stats.encode_ns_total) +
             " snapshot_ns_total=" + std::to_string(stats.snapshot_ns_total) +
             " diff_ns_total=" + std::to_string(stats.diff_ns_total));
  }
}

}  // namespace entry_impl

}  // namespace grc
