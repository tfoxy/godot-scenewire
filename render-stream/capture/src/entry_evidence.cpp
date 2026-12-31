#include "rs_platform.h"
#include "rs_texture_preview_producer.h"
#include "rs_detach_release.h"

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
#ifdef GRC_HEAP_ACCOUNTING
extern "C" std::size_t grc_heap_allocated_bytes();
#endif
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

namespace {

#if SCENEWIRE_DEV_PATHS
// Transactions written per sink (both sinks advance together).
int64_t stream_transactions() {
  if (g_stream.publisher == nullptr) {
    return 0;
  }
  const bool full = g_stream.publisher->has_sink(rs2::Encoding::Full);
  const rs2::Encoding encoding = full ? rs2::Encoding::Full : rs2::Encoding::Patch;
  return static_cast<int64_t>(g_stream.publisher->transactions(encoding));
}
#endif

}  // namespace

namespace entry_impl {

#if SCENEWIRE_DEV_PATHS
// Writes `text` to the evidence directory, or to stdout when there is none.
void emit(const std::string &name, const std::string &text) {
  if (g_state.evidence_ready) {
    const std::string path = path_join(g_state.evidence_dir, name);
    if (!write_file(path, text)) {
      log_line("could not write " + path);
    }
    return;
  }
  log_line("evidence " + name + " " + text);
}

// LS3: a load-lifetime evidence file (result.json, counters.json, capture-api.json, ...), always
// at GRC_EVIDENCE_DIR itself; emit() writes into the current arm's directory.
void emit_load(const std::string &name, const std::string &text) {
  if (g_state.evidence_ready) {
    const std::string path = path_join(g_rearm.evidence_root, name);
    if (!write_file(path, text)) {
      log_line("could not write " + path);
    }
    return;
  }
  log_line("evidence " + name + " " + text);
}

// LAR0: evidence/registry.json, beside counters.json, when GRC_ADOPT=arm configured the registry
// (registry-off included: it reports `enabled: false`). GRC_ADOPT=off, or no evidence directory,
// writes nothing (its timeline is no stdout line).
void emit_registry() {
  if (g_state.evidence_ready && rs::registry_stats().configured) {
    emit_load("registry.json", rs::registry_json());
  }
}
#endif

}  // namespace entry_impl

namespace {

#if SCENEWIRE_DEV_PATHS
// HTR: the `headless_texture_release` object (result.json and its evidence file).
void htr_fields(JsonWriter *json) {
  const rs::ReleaseStats st = rs::texture_release_stats();
  json->object_begin();
  json->field("env", g_state.htr_env);
  json->field("state", g_state.htr_state);
  json->field_or_null("reason", g_state.htr_reason);
  json->field("display_server", g_state.display_server);
  json->field("fault", std::string(rs::texture_release_fault_name(g_state.htr_fault)));
  json->field("released", st.released);
  json->field("released_bytes", st.released_bytes);
  json->field("released_then_unheld", st.released_then_unheld);
  json->field("kept_adopted", st.kept_adopted);
  json->field("kept_adopted_bytes", st.kept_adopted_bytes);
  json->key("skipped").object_begin();
  json->field("inactive", st.skipped_inactive);
  json->field("refused", st.skipped_refused);
  json->field("format", st.skipped_format);
  json->field("omitted", st.skipped_omitted);
  json->object_end();
  json->field("release_ns_total", st.release_ns_total);
  json->field("release_ns_max", st.release_ns_max);
  // Every create while the variable is set (off included): the hook's own time, the forward out.
  json->key("timed").object_begin();
  json->field("creates", st.timed_creates);
  json->field("hook_ns_total", st.hook_ns_total);
  json->field("hook_ns_max", st.hook_ns_max);
  json->field("forward_ns_total", st.forward_ns_total);
  json->object_end();
  if (g_state.htr_mode == rs::TextureReleaseMode::Always) {
    auto &evict = rs::evict_stats();
    evict.queue = rs::evict_queue().counts();
    json->key("evict").object_begin();
    rs::evict_fields(json, evict);
    json->object_end();
  }
  json->object_end();
}
#endif

}  // namespace

namespace entry_impl {

#if SCENEWIRE_DEV_PATHS
std::string result_json() {
  JsonWriter json;
  json.object_begin();
  json.field("schema", std::string("render-stream-capture-result/1"));
  json.field("status", g_state.status);
  json.field("calibration_source", g_state.calibration_source);
  if (g_state.calibration_source == "derived") {
    json.field("derive_census", std::string("not-run"));
    json.field_or_null("derive_error", g_state.derive_error);
  }
  json.field_or_null("reason", g_state.reason);
  json.field("vptr_written", g_state.vptr_written);
  json.field("disarmed", g_state.disarmed);
  json.field_or_null("unarmed_restore", g_state.unarmed_restore_phase);  // LS0
  json.field_or_null("standby_restore", g_state.standby_restore_phase);  // LS3
  if (g_state.shadow.built()) {
    // the two tables and which one the singleton carries now.
    const ShadowVtable::Table t = g_state.shadow.published();
    json.key("vtable").object_begin();
    json.field("published", std::string(t == ShadowVtable::Table::Armed     ? "armed"
                                        : t == ShadowVtable::Table::Standby ? "standby"
                                        : t == ShadowVtable::Table::Lean ? "lean"
                                                                            : "engine"));
    json.field("armed_slots", static_cast<int64_t>(g_state.shadow.armed_slots()));
    json.field("standby_slots", static_cast<int64_t>(g_state.shadow.standby_slots()));
    json.field("standby_fault", std::string(rs::standby_fault_name(g_state.standby_fault)));
    json.key("standby_hooks").array_begin();
    for (size_t i = 0; i < g_state.plan.replacements.size(); ++i) {
      if (g_state.plan.replacements[i].standby) {
        json.string(g_state.plan.planned[i]);
      }
    }
    json.array_end();
    json.object_end();
  }
  json.field_or_null("display_server", g_state.display_server);
  json.field_or_null("rendering_driver", g_state.rendering_driver);
  json.field_or_null("rendering_method", g_state.rendering_method);
  // Additive (gate 0): the schema string is unchanged.
  json.key("stream").object_begin();
  json.field_or_null("path", g_stream.path);
  json.field_or_null("patch_path", g_stream.patch_path);
  json.field("status", g_stream.status);
  json.field_or_null("reason", g_stream.reason);
  json.field("transactions", stream_transactions());
  // Additive: the policy, and under skip the mirror's counters.
  const bool skip = g_stream.unknown_item_policy == rs2::UnknownItemPolicy::Skip;
  json.field("unknown_item_policy", std::string(skip ? "skip" : "strict"));
  if (skip) {
    const rs::MirrorStats stats = rs::mirror_stats();
    json.key("unknown_items").object_begin();
    json.field("unknown_calls", static_cast<int64_t>(stats.unknown_calls));
    json.field("unknown_rids_named", static_cast<int64_t>(stats.unknown_rids_named));
    json.field("unknown_rids", static_cast<int64_t>(stats.unknown_rids));
    json.field("withheld_items", static_cast<int64_t>(stats.withheld_items));
    json.field("rekeyed_items", static_cast<int64_t>(stats.rekeyed_items));
    json.object_end();
  } else {
    json.field_null("unknown_items");
  }
  {
    json.key("gate8").object_begin();
    json.field("file_stream_version", static_cast<int64_t>(rs2::kProtocolVersionNumber));
    {
      json.key("hints").object_begin();
      json.field("on", g_hints.on);
      json.field("budget_bytes", static_cast<int64_t>(g_hints.budget));
      json.field("sabotage", std::string(rs::hints::sabotage_name(g_hints.sabotage)));
      json.field("sources_create", static_cast<int64_t>(g_hints.sources_create));
      json.field("sources_warm", static_cast<int64_t>(g_hints.sources_warm));
      json.field("sources_integrator", static_cast<int64_t>(g_hints.sources_integrator));
      json.field("integrator_listed", static_cast<int64_t>(g_hints.paths.index.size()));
      json.key("integrator_missing").array_begin();
      for (const auto &path : g_hints.integrator_missing) json.string(path);
      json.array_end();
      json.field("skipped_inline", static_cast<int64_t>(g_hints.skipped_inline));
      json.field("added", static_cast<int64_t>(g_hints.added));
      json.field("removed_freed", static_cast<int64_t>(g_hints.removed_freed));
      json.field("removed_changed", static_cast<int64_t>(g_hints.removed_changed));
      json.field("budget_drops", static_cast<int64_t>(g_hints.budget_drops));
      json.field("table_peak", static_cast<int64_t>(g_hints.table_peak));
      json.field("admitted_bytes_max", static_cast<int64_t>(g_hints.admitted_bytes_max));
      json.field("pinned_max", static_cast<int64_t>(g_hints.pinned_max));
      json.field("live_hints", static_cast<int64_t>(
                                   g_live.hub != nullptr ? g_live.hub->hints_sent() : 0));
      json.field("live_unhints", static_cast<int64_t>(
                                     g_live.hub != nullptr ? g_live.hub->unhints_sent() : 0));
      json.field("file_hints", static_cast<int64_t>(g_hints.file_hints));
      json.field("file_unhints", static_cast<int64_t>(g_hints.file_unhints));
      json.field("store_writes", static_cast<int64_t>(g_hints.store_writes));
      json.field("store_failures", static_cast<int64_t>(g_hints.store_failures));
      json.field("sibling_at_hint", static_cast<int64_t>(
                                        g_live.served != nullptr
                                            ? g_live.served->hinted_siblings_queued()
                                            : 0));
      json.object_end();
    }
    {
      // VS2 (viewport-surfaces-design.md Q7): the viewport family's account, at every version
      // (the family is hooked by capability). Counters from the mirror (zero unless live).
      const rs::MirrorStats ms = rs::mirror_stats();
      json.key("viewports").object_begin();
      json.field("mode", std::string(rs2::to_wire(viewports_mode())));
      json.field("hooked", hooks_viewports_planned());
      json.field("live", g_viewports.live);
      json.field("created", static_cast<int64_t>(ms.created));
      json.field("adopted", static_cast<int64_t>(ms.adopted));
      json.field("freed", static_cast<int64_t>(ms.freed));
      json.field("proxies", static_cast<int64_t>(ms.proxies));
      json.field("proxies_bound_rid", static_cast<int64_t>(ms.proxies_bound_rid));
      json.field("proxies_bound_adjacency", static_cast<int64_t>(ms.proxies_bound_adjacency));
      json.field("proxies_bound_texture", static_cast<int64_t>(ms.proxies_bound_texture));
      json.field("proxies_bound_node_route", static_cast<int64_t>(ms.proxies_bound_node_route));
      json.field("proxies_adopted", static_cast<int64_t>(ms.proxies_adopted));
      json.field("proxies_unresolved", static_cast<int64_t>(ms.proxies_unresolved));
      json.field("unresolved_now", static_cast<int64_t>(ms.unresolved_now));
      json.field("node_route_tried", static_cast<int64_t>(ms.node_route_tried));
      json.field("unknown_viewport_calls", static_cast<int64_t>(ms.unknown_viewport_calls));
      json.field("renders_3d", static_cast<int64_t>(ms.renders_3d));
      const auto &once = g_stream.once_hold.counters();
      json.field("once_drawings", static_cast<int64_t>(once.drawings));
      json.field("once_engaged", static_cast<int64_t>(once.engaged));
      json.field("once_released", static_cast<int64_t>(once.released));
      json.field("once_given_up", static_cast<int64_t>(once.given_up));
      json.field("once_held_bytes_max", static_cast<int64_t>(g_stream.once_held_bytes));
      json.object_end();
    }
    {
      // LAR7: where the carried shader clock began (rs_shader_clock.h). Evidence only: the wire
      // carries the clock's total per transaction and nothing about its origin.
      const rs::ShaderClock &clock = rs::shader_clock();
      json.key("shader_clock").object_begin();
      json.field("source", std::string(rs::shader_clock_source()));
      json.field("origin", std::string(rs::shader_clock_origin()));
      json.field("first_tick_process_frames", clock.start_process_frames);
      json.field("first_tick_frames_drawn", clock.start_drawn);
      json.field("draws_missed", rs::shader_clock_draws_missed());
      json.field("ticks", static_cast<int64_t>(clock.ticks));
      json.field("draws", static_cast<int64_t>(clock.draws));
      json.object_end();
    }
    {
      const rs::MirrorStats ms = rs::mirror_stats();
      json.key("mesh_dynamic").object_begin();
      json.field("mode", std::string(rs2::to_wire(g_stream.mesh_dynamic.mode)));
      json.field("frames", static_cast<int64_t>(g_stream.mesh_dynamic.frames));
      json.field("max_bytes", static_cast<int64_t>(g_stream.mesh_dynamic.max_bytes));
      json.field("meshes_dynamic", static_cast<int64_t>(ms.meshes_dynamic));
      json.field("promotions", static_cast<int64_t>(ms.mesh_promotions));
      json.field("content_changes", static_cast<int64_t>(ms.mesh_content_changes));
      json.object_end();
      // content_version digests made and identical re-records kept.
      json.key("content_version").object_begin();
      json.field("digests", static_cast<int64_t>(ms.cv_digests));
      json.field("rerecords_kept", static_cast<int64_t>(ms.cv_rerecords_kept));
      json.object_end();
      if (rs::mirror_instance().multimesh_options().enabled) {
        // PM1: additive, /11 with the multimesh hooks only.
        json.key("multimesh").object_begin();
        json.field("live", static_cast<int64_t>(ms.live_multimeshes));
        json.field("unknown", static_cast<int64_t>(ms.multimesh_unknown));
        json.field("rejected", static_cast<int64_t>(ms.multimesh_rejected));
        json.field("unchanged", static_cast<int64_t>(ms.multimesh_unchanged));
        json.object_end();
      }
      if (rs::mirror_instance().particles_options().enabled) {
        // PM5: additive, /12 with the hooks only.
        const rs::PpmStats ppm = rs::adopt_particles_stats();
        json.key("particles").object_begin();
        json.field("live", static_cast<int64_t>(ms.live_particles));
        json.field("unknown", static_cast<int64_t>(ms.particles_unknown));
        json.field("builtin_resolved", static_cast<int64_t>(ppm.builtin_resolved));
        json.field("builtin_unresolved", static_cast<int64_t>(ppm.builtin_unresolved));
        json.field("unknown_shader_keyed", static_cast<int64_t>(ppm.unknown_shader_keyed));
        // LAR4: the process-material queue (rs_mirror.h take_ppm_candidates).
        json.field("unknown_shader_registered", static_cast<int64_t>(ppm.unknown_shader_registered));
        json.field("ppm_drains", static_cast<int64_t>(ppm.drains));
        json.field("ppm_scans", static_cast<int64_t>(rs::mirror_instance().ppm_scans()));
        json.field("unknown_material_keyed", static_cast<int64_t>(ppm.unknown_material_keyed));
        json.field("pump_fired", static_cast<int64_t>(g_state.pump_fired));
        json.field("pump_skipped", static_cast<int64_t>(g_state.pump_skipped));
        json.field("shim_synthesized", static_cast<int64_t>(rs::particles_shim().synthesized()));
        json.field("shim_engine_allocated",
                   static_cast<int64_t>(rs::particles_shim().engine_allocated()));
        // additive, written only under GRC_FREEZE_PARTICLES=on, so a
        // live leg reads the grant from host evidence (the wire carries nothing about it).
        if (g_stream.freeze_particles) {
          json.field("frozen", true);
        }
        if (g_stream.gate8.adopt) {
          // PM7: pre-arm emitters, under GRC_ADOPT=arm.
          const rs::EmitterAdoptStats e = rs::adopt_emitter_stats();
          json.key("adoption").object_begin();
          json.field("emitters", static_cast<int64_t>(e.emitters));
          json.field("refused", static_cast<int64_t>(e.refused));
          // LAR5 (F1): an emitter the registry does not hold (older than the hooks).
          json.field("refused_preload_particles",
                     static_cast<int64_t>(e.refused_preload_particles));
          json.field("meshes", static_cast<int64_t>(e.meshes));
          json.field("ppm_materials", static_cast<int64_t>(e.ppm_materials));
          json.field("ppm_registry", static_cast<int64_t>(e.ppm_registry));
          json.field("ppm_shaders", static_cast<int64_t>(e.ppm_shaders));
          json.field("ppm_params", static_cast<int64_t>(e.ppm_params));
          json.field("ppm_getter_values", static_cast<int64_t>(e.ppm_getter_values));
          json.field("ppm_getter_missing", static_cast<int64_t>(e.ppm_getter_missing));
          json.field("ppm_refused", static_cast<int64_t>(e.ppm_refused));
          json.field("ppm_refused_no_shader", static_cast<int64_t>(e.ppm_refused_no_shader));
          json.field("ppm_builtin", static_cast<int64_t>(e.ppm_builtin));
          json.field("ppm_refused_material", static_cast<int64_t>(e.ppm_refused_material));
          json.field("other_materials", static_cast<int64_t>(e.other_materials));
          json.field("subemitters", static_cast<int64_t>(e.subemitters));
          json.field("adopt_ns", static_cast<int64_t>(e.adopt_ns));
          json.object_end();
        }
        json.object_end();
      }
    }
    {
      json.field("texture_delivery", rs::texture_delivery_policy().mode);
      const rs::DeliveryStats delivery = rs::texture_delivery_stats();
      json.key("delivery_stats").object_begin();
      json.field("block_built", delivery.block_built);
      json.field("block_bytes", delivery.block_bytes);
      json.field("block_declined", delivery.block_declined);
      if (g_stream.basis) {
        // The lazy generated variants and their encode cost, under the codec's name.
        const std::string codec = rs::generated_codec_name(g_stream.basis_config.codec);
        const rs::BasisStats basis = rs::texture_delivery_basis_stats();
        if (g_stream.basis_config.codec == rs::GeneratedCodec::Uastc)
          json.field("uastc_level", static_cast<int64_t>(g_stream.basis_config.uastc_level));
        json.field((codec + "_built").c_str(), basis.built);
        json.field((codec + "_bytes").c_str(), basis.bytes);
        json.field((codec + "_failed").c_str(), basis.failed);
        json.field((codec + "_stale").c_str(), basis.stale);
        json.field((codec + "_declined_updated").c_str(), basis.declined_updated);
        json.field((codec + "_declined_format").c_str(), basis.declined_format);
        json.field((codec + "_declined_small").c_str(), basis.declined_small);
        json.field("encodes_submitted", basis.encodes_submitted);
        json.field("encodes_run", basis.encodes_run);
        const auto live_basis = rs::mirror_instance().live_basis_stats();
        if (g_stream.basis_config.codec == rs::GeneratedCodec::Astc) {
          json.field("codec", codec);
          // How much of the totals was the variant reduced to 4096.
          json.field("astc4096_built", basis.reduced.built);
          json.field("astc4096_failed", basis.reduced.failed);
          json.field("astc4096_encodes_run", basis.reduced.encodes_run);
          json.field("astc4096_cache_hits", basis.reduced.cache_hits);
          json.field("astc_pending_published", live_basis.pending_published);
          json.field("astc_pending_settled", live_basis.pending_settled);
          json.field("astc_pending_fallback", live_basis.pending_fallback);
          json.field("cache_misses", basis.cache_misses);
          json.field("queue_us_total", static_cast<int64_t>(basis.queue_ns_total / 1000));
          json.field("queue_us_max", static_cast<int64_t>(basis.queue_ns_max / 1000));
        }
        json.field((codec + "_demand_skips").c_str(), live_basis.skipped);
        json.field((codec + "_demand_reactivations").c_str(), live_basis.reactivated);
        json.field((codec + "_abandoned").c_str(), live_basis.abandoned);
        json.field("cache_hits", basis.cache_hits);
        json.field("encode_workers", static_cast<int64_t>(g_stream.basis_config.encode_workers));
        json.field("encode_us_total", static_cast<int64_t>(basis.encode_ns_total / 1000));
        json.field("encode_us_max", static_cast<int64_t>(basis.encode_ns_max / 1000));
        json.field("encode_px_total", static_cast<int64_t>(basis.encode_px_total));
        json.field("fault", std::string(g_stream.basis_config.fault_perturb
                                           ? "perturb-ktx2"
                                           : g_stream.basis_config.fault_corrupt ? "corrupt-ktx2" : "none"));
      }
      json.object_end();
    }
    json.field("adopt", std::string(g_stream.gate8.adopt ? "arm" : "off"));
    json.field("texture_decode", std::string(g_stream.gate8.decode_engine ? "engine" : "off"));
    json.field("float_formats", g_stream.gate8.float_formats);
    json.key("adopt_stats").object_begin();
    json.field("fingerprint_hash_count", static_cast<int64_t>(g_state.fingerprint_hash_count));
    json.field("fingerprint_ns", static_cast<int64_t>(g_state.fingerprint_ns));
    json.field("fingerprint_async", g_state.fingerprint_async);
    json.key("identity_ready_ms").float64(g_state.identity_ready_ms);
    json.field("identity_wait_frames", static_cast<int64_t>(g_state.identity_wait_frames));
    json.field("requests_queued_on_identity", static_cast<int64_t>(g_state.requests_queued_on_identity));
    json.field("ran", g_stream.adopt_stats.ran);
    json.field("canvases", static_cast<int64_t>(g_stream.adopt_stats.canvases));
    json.field("layers", static_cast<int64_t>(g_stream.adopt_stats.layers));
    json.field("items", static_cast<int64_t>(g_stream.adopt_stats.items));
    // G8a: the residue (RS-only canvas/item RIDs with no node) is only discovered when a later
    // call names one: under skip the mirror counts every distinct one; under strict the first
    // one is the sticky pre-existing-object failure, so the count is not known (null).
    if (!g_stream.gate8.adopt) {
      json.field("residue", static_cast<int64_t>(0));
    } else if (g_stream.unknown_item_policy == rs2::UnknownItemPolicy::Skip) {
      json.field("residue", static_cast<int64_t>(rs::mirror_stats().unknown_rids_named));
    } else {
      json.field_null("residue");
    }
    if (g_stream.gate8.adopt) {
      const rs::AdoptStats &a = g_stream.adopt_stats;
      json.field_or_null("error", a.error);
      json.field("hidden", static_cast<int64_t>(a.hidden));
      json.field("top_level", static_cast<int64_t>(a.top_level));
      json.field("redraws", static_cast<int64_t>(a.redraws));
      json.field("canvas_modulates", static_cast<int64_t>(a.canvas_modulates));
      json.field("lights", static_cast<int64_t>(a.lights));
      json.field("materials", static_cast<int64_t>(a.materials));
      json.field("canvas_groups", static_cast<int64_t>(a.canvas_groups));
      json.field("backbuffer_copies", static_cast<int64_t>(a.backbuffer_copies));
      if (std::find(g_state.plan.planned.begin(), g_state.plan.planned.end(),
                    "canvas_item_set_use_identity_transform") != g_state.plan.planned.end()) {
        // UIT: additive, where the hook is planned only.
        json.field("identity_transforms", static_cast<int64_t>(a.identity_transforms));
      }
      json.field("non_root_viewports", static_cast<int64_t>(a.non_root_viewports));
      // VS2 (Q4): viewports the walk adopted and the layers inside them (0 unless live).
      json.field("viewports_adopted", static_cast<int64_t>(a.viewports_adopted));
      json.field("viewport_layers", static_cast<int64_t>(a.viewport_layers));
      json.field("walk_ns", static_cast<int64_t>(a.walk_ns));
      json.field("apply_ns", static_cast<int64_t>(a.apply_ns));
      json.field("engine_ns", static_cast<int64_t>(a.engine_ns));
      json.field("total_ns", static_cast<int64_t>(a.total_ns));
      json.field("max_items", static_cast<int64_t>(g_stream.max_items));
      json.field("max_commands", static_cast<int64_t>(g_stream.max_commands));
      // G8r (D6, D7): lazy resource adoption's account.
      const rs::AdoptResourceStats r = rs::adopt_resource_stats();
      json.field("fault", std::string(rs::adopt_fault_name(g_stream.adopt_fault)));
      // LAR6 (resolve-queue-only): the mirror scans the frame drains made (material refs + ppm).
      json.field("resolve_scans", static_cast<int64_t>(rs::adopt_resolve_scans()));
      const auto staged = rs::adopt_stage_stats();
      json.key("staged").object_begin();
      json.field("budget_us", static_cast<int64_t>(staged.budget_us));
      json.field("queue_at_arm", static_cast<int64_t>(staged.queue_at_arm));
      json.field("queued", static_cast<int64_t>(staged.queued));
      json.field("frames_to_drain", static_cast<int64_t>(staged.frames_to_drain));
      json.field("max_frame_us", static_cast<int64_t>(staged.max_frame_us));
      json.field("max_texture_us", static_cast<int64_t>(staged.max_texture_us));
      json.field("readback_bytes", static_cast<int64_t>(staged.readback_bytes));
      json.field("arm_to_first_publish_us", static_cast<int64_t>(staged.arm_to_first_publish_us));
      json.field("pending", static_cast<int64_t>(staged.pending));
      json.object_end();
      json.key("resources").object_begin();
      json.field("textures", static_cast<int64_t>(r.textures));
      json.field("textures_reload", static_cast<int64_t>(r.textures_reload));
      json.field("textures_current", static_cast<int64_t>(r.textures_current));
      json.field("textures_creation", static_cast<int64_t>(r.textures_creation));
      json.field("textures_canvas", static_cast<int64_t>(r.textures_canvas));
      json.field("canvas_registry", static_cast<int64_t>(r.canvas_registry));
      json.field("canvas_residual", static_cast<int64_t>(r.canvas_residual));
      json.field("atlas_pages", static_cast<int64_t>(r.atlas_pages));
      json.field("compressed", static_cast<int64_t>(r.compressed));
      json.field("from_update", static_cast<int64_t>(r.from_update));
      json.field("decoded", static_cast<int64_t>(r.decoded));
      json.field("textures_registry", static_cast<int64_t>(r.textures_registry));  // LAR6
      json.field("textures_refused", static_cast<int64_t>(r.textures_refused));
      json.field("refused_no_image", static_cast<int64_t>(r.refused_no_image));
      json.field("refused_canvas_empty", static_cast<int64_t>(r.refused_canvas_empty));
      json.field("refused_not_2d_unproven", static_cast<int64_t>(r.refused_not_2d_unproven));
      json.field("node_proven", static_cast<int64_t>(r.node_proven));
      // VS2 (viewport-surfaces-design.md Q3b): proxies and viewport textures by registry kind,
      // and the node route (rs_adopt.h AdoptResourceStats).
      json.field("refused_viewport", static_cast<int64_t>(r.refused_viewport));
      json.field("proxies", static_cast<int64_t>(r.proxies));
      json.field("proxies_viewport", static_cast<int64_t>(r.proxies_viewport));
      json.field("proxies_render_target", static_cast<int64_t>(r.proxies_render_target));
      json.field("proxies_base", static_cast<int64_t>(r.proxies_base));
      json.field("proxies_unbased", static_cast<int64_t>(r.proxies_unbased));
      json.field("proxies_reresolved", static_cast<int64_t>(r.proxies_reresolved));
      json.field("node_route_passes", static_cast<int64_t>(r.node_route_passes));
      json.field("node_route_items", static_cast<int64_t>(r.node_route_items));
      json.field("node_route_bound", static_cast<int64_t>(r.node_route_bound));
      json.field("node_route_missed", static_cast<int64_t>(r.node_route_missed));
      json.field("node_route_ns", static_cast<int64_t>(r.node_route_ns));
      json.field("meshes", static_cast<int64_t>(r.meshes));
      json.field("mesh_surfaces", static_cast<int64_t>(r.mesh_surfaces));
      json.field("meshes_refused", static_cast<int64_t>(r.meshes_refused));
      json.field("multimeshes", static_cast<int64_t>(r.multimeshes));
      json.field("multimeshes_refused", static_cast<int64_t>(r.multimeshes_refused));
      json.field("refused_preload_multimesh", static_cast<int64_t>(r.refused_preload_multimesh));
      json.field("refused_mm_edited_dummy", static_cast<int64_t>(r.refused_mm_edited_dummy));
      json.field("refused_mm_buffer", static_cast<int64_t>(r.refused_mm_buffer));
      // LAR6: the off-main queue and the one refused map.
      json.field("offmain_queued", static_cast<int64_t>(r.offmain_queued));
      json.field("offmain_drained", static_cast<int64_t>(r.offmain_drained));
      json.field("offmain_adopted", static_cast<int64_t>(r.offmain_adopted));
      json.field("offmain_dropped", static_cast<int64_t>(r.offmain_dropped));
      json.field("refused_live", static_cast<int64_t>(r.refused_live));
      json.field("fonts", static_cast<int64_t>(r.fonts));
      json.field("cached_compressed", static_cast<int64_t>(r.cached_compressed));
      json.field("cache_paths", static_cast<int64_t>(r.cache_paths));
      json.field("census_ns", static_cast<int64_t>(r.census_ns));
      json.field("census_slices", static_cast<int64_t>(r.census_slices));
      json.field("census_slice_max_ns", static_cast<int64_t>(r.census_slice_max_ns));
      json.field("census_unit_max_ns", static_cast<int64_t>(r.census_unit_max_ns));
      json.field("census_imported_hits", static_cast<int64_t>(r.census_imported_hits));
      json.field("census_listing_mode", r.census_listing_mode);
      json.field("census_unit_max_kind", r.census_unit_max_kind);
      json.field("census_unit_max_path", r.census_unit_max_path);
      json.field("census_unit_max_entries", static_cast<int64_t>(r.census_unit_max_entries));
      json.field("lookup_ns", static_cast<int64_t>(r.lookup_ns));
      json.object_end();
      // G8m (D11, D12, Q5): material and shader adoption's account (`materials` above is G8a's
      // count of adopted items that draw with a material).
      const rs::AdoptMaterialStats ms = rs::adopt_material_stats();
      json.key("material_adoption").object_begin();
      json.field("materials", static_cast<int64_t>(ms.materials));
      json.field("materials_registry", static_cast<int64_t>(ms.materials_registry));  // LAR3
      json.field("shader_materials", static_cast<int64_t>(ms.shader_materials));
      json.field("canvas_item_materials", static_cast<int64_t>(ms.canvas_item_materials));
      json.field("at_arm", static_cast<int64_t>(ms.at_arm));
      json.field("materials_refused", static_cast<int64_t>(ms.materials_refused));
      json.field("shaders", static_cast<int64_t>(ms.shaders));
      json.field("shaders_registry", static_cast<int64_t>(ms.shaders_registry));  // LAR3
      json.field("shaders_builtin", static_cast<int64_t>(ms.shaders_builtin));
      json.field("shaders_include_refused", static_cast<int64_t>(ms.shaders_include_refused));
      json.field("shaders_lazy", static_cast<int64_t>(ms.shaders_lazy));
      json.field("shaders_refused", static_cast<int64_t>(ms.shaders_refused));
      json.field("params", static_cast<int64_t>(ms.params));
      json.field("default_textures", static_cast<int64_t>(ms.default_textures));
      json.field("instance_params", static_cast<int64_t>(ms.instance_params));
      json.field("resolve_passes", static_cast<int64_t>(ms.resolve_passes));
      json.field("pending_refs", static_cast<int64_t>(ms.pending_refs));  // LAR3
      json.field("nodes_added", static_cast<int64_t>(ms.nodes_added));
      json.field("items_adopted", static_cast<int64_t>(ms.items_adopted));
      json.field("node_map_connected", ms.node_map_connected);
      json.field("arm_ns", static_cast<int64_t>(ms.arm_ns));
      json.field("arm_tag_node_map_calls", static_cast<int64_t>(ms.arm_tag_node_map_calls));
      json.key("arm_resolve_round_ns").array_begin();
      for (const auto ns : ms.arm_resolve_round_ns) json.integer(static_cast<int64_t>(ns));
      json.array_end();
      json.field("arm_tag_node_map_ns", static_cast<int64_t>(ms.arm_tag_node_map_ns));
      json.field("arm_resolve_pending_ns", static_cast<int64_t>(ms.arm_resolve_pending_ns));
      json.field("arm_shader_cached_ns", static_cast<int64_t>(ms.arm_shader_cached_ns));
      json.field("arm_shader_readback_ns", static_cast<int64_t>(ms.arm_shader_readback_ns));
      json.field("arm_shader_preprocessed_ns", static_cast<int64_t>(ms.arm_shader_preprocessed_ns));
      json.field("arm_shader_get_code_ns", static_cast<int64_t>(ms.arm_shader_get_code_ns));
      json.field("arm_shader_temp_setup_ns", static_cast<int64_t>(ms.arm_shader_temp_setup_ns));
      json.field("arm_shader_temp_set_code_ns", static_cast<int64_t>(ms.arm_shader_temp_set_code_ns));
      json.field("arm_shader_temp_get_rid_ns", static_cast<int64_t>(ms.arm_shader_temp_get_rid_ns));
      json.field("arm_shader_temp_free_ns", static_cast<int64_t>(ms.arm_shader_temp_free_ns));
      json.field("arm_shader_adopt_ns", static_cast<int64_t>(ms.arm_shader_adopt_ns));
      json.field("arm_shader_defaults_ns", static_cast<int64_t>(ms.arm_shader_defaults_ns));
      json.field("arm_material_params_ns", static_cast<int64_t>(ms.arm_material_params_ns));
      json.field("arm_instance_params_ns", static_cast<int64_t>(ms.arm_instance_params_ns));
      json.field("arm_texture_warm_ns", static_cast<int64_t>(ms.arm_texture_warm_ns));
      json.field("arm_texture_queued_ns", static_cast<int64_t>(ms.arm_texture_queued_ns));
      json.field("arm_texture_other_ns", static_cast<int64_t>(ms.arm_texture_other_ns));
      json.field("arm_resolve_rounds", static_cast<int64_t>(ms.arm_resolve_rounds));
      json.field("arm_shader_cached", static_cast<int64_t>(ms.arm_shader_cached));
      json.field("arm_shader_readback", static_cast<int64_t>(ms.arm_shader_readback));
      json.field("arm_shader_preprocessed", static_cast<int64_t>(ms.arm_shader_preprocessed));
      json.field("arm_material_calls", static_cast<int64_t>(ms.arm_material_calls));
      json.field("arm_instance_items", static_cast<int64_t>(ms.arm_instance_items));
      json.field("arm_texture_warm", static_cast<int64_t>(ms.arm_texture_warm));
      json.field("arm_texture_queued", static_cast<int64_t>(ms.arm_texture_queued));
      json.field("arm_texture_other", static_cast<int64_t>(ms.arm_texture_other));
      json.field("arm_texture_references", static_cast<int64_t>(ms.arm_texture_references));
      json.field("arm_texture_in_flight", static_cast<int64_t>(ms.arm_texture_in_flight));
      json.field("arm_default_textures", static_cast<int64_t>(ms.arm_default_textures));
      json.field("arm_texture_in_flight_ns", static_cast<int64_t>(ms.arm_texture_in_flight_ns));
      json.field("arm_default_textures_ns", static_cast<int64_t>(ms.arm_default_textures_ns));
      json.field("resolve_ns", static_cast<int64_t>(ms.resolve_ns));
      json.object_end();
    }
    json.object_end();
    // The decode seam's totals since arm (per-texture
    // times are the hook log's `decode_ns`).
    const rs::DecodeStats decode = rs::texture_decode_stats();
    json.key("decode_stats").object_begin();
    json.field("decoded", decode.decoded);
    json.field("declined", decode.declined);
    json.field("decoded_bytes", decode.decoded_bytes);
    json.field("decode_ns_total", decode.decode_ns_total);
    json.field("decode_ns_max", decode.decode_ns_max);
    json.object_end();
    json.object_end();
  }
  // Additive (G8kw): present only under GRC_TEXTURE_WORKERS=<N>.
  if (g_stream.workers.async()) {
    const rs::TextureWorkerPool::Stats pool = rs::texture_worker_pool().stats();
    const rs::HoldBack::Stats &hold = g_stream.holdback.stats();
    json.key("texture_workers").object_begin();
    json.field("workers", static_cast<int64_t>(g_stream.workers.workers));
    json.field("min_bytes", static_cast<int64_t>(g_stream.workers.min_bytes));
    json.field("delay_ms", static_cast<int64_t>(g_stream.workers.delay_ms));
    json.field("fault", std::string(g_stream.workers.fault_publish_before_ready
                                        ? "publish-before-ready"
                                        : "none"));
    json.field("publish_pending", g_stream.workers.publish_pending);
    json.field("pending_published", static_cast<int64_t>(rs::mirror_instance().pending_published()));
    json.field("jobs", static_cast<int64_t>(pool.submitted));
    json.field("completed", static_cast<int64_t>(pool.completed));
    json.field("max_queued", static_cast<int64_t>(pool.max_queued));
    json.field("busy_ns", static_cast<int64_t>(pool.busy_ns));
    json.field("max_job_ns", static_cast<int64_t>(pool.max_job_ns));
    json.field("snapshots_offered", static_cast<int64_t>(hold.offered));
    json.field("held_callbacks", static_cast<int64_t>(hold.held_callbacks));
    json.field("published_late", static_cast<int64_t>(hold.published_late));
    json.field("coalesced", static_cast<int64_t>(hold.coalesced));
    json.field("evicted", static_cast<int64_t>(hold.evicted));
    json.field("max_lag_frames", static_cast<int64_t>(hold.max_lag_frames));
    json.field("max_held", static_cast<int64_t>(hold.max_held));
    json.object_end();
  }
  json.object_end();
  // Additive (G1c2).
  json.key("live").object_begin();
  json.field("status", g_live.status);
  json.field_or_null("listen", g_live.listen);
  json.field_or_null("address", g_live.address);
  json.field("port", g_live.port);
  json.field_or_null("reason", g_live.reason);
  json.field("connections",
             static_cast<int64_t>(g_live.hub != nullptr ? g_live.hub->connections() : 0));
  json.object_end();
  // Additive (G8kc): present only under GRC_TEXTURE_CACHE_DIR, so every other run's result.json
  // is unchanged. derivations is what the cache did not have: the engine decodes this session ran.
  auto cache_stats = g_stream.final_texture_cache_stats;
  if (!cache_stats && rs::texture_cache().enabled()) {
    cache_stats = rs::texture_cache().stats();
  }
  if (cache_stats) {
    const rs::CacheStats &cache = *cache_stats;
    const rs::DecodeStats decode = rs::texture_decode_stats();
    json.key("texture_cache").object_begin();
    json.field("max_bytes", static_cast<int64_t>(g_stream.texture_cache_max_bytes));
    json.field("hits", cache.hits);
    json.field("misses", cache.misses);
    json.field("corrupt", cache.corrupt);
    json.field("puts", cache.puts);
    json.field("evicted", cache.evicted);
    json.field("bytes_hit", cache.bytes_hit);
    json.field("bytes_put", cache.bytes_put);
    json.field("entries", cache.entries);
    json.field("files", cache.files);
    json.field("bytes", cache.bytes);
    json.field("derivations", decode.decoded);
    // The encodes this session ran (a warm cache serves them: zero).
    json.field("encodes", rs::texture_delivery_basis_stats().encodes_run);
    json.object_end();
  }
  // Additive (the headless CanvasTexture shim): present only when GRC_HEADLESS_CANVAS_TEXTURE is
  // set, so every run without the opt-in keeps its result.json unchanged.
  if (g_state.ct_shim_env_set) {
    json.key("canvas_texture_shim").object_begin();
    json.field("env", g_state.ct_shim_env);
    // HSD: true when the variable was unset (or `auto`) and the headless default armed it
    json.field("default", g_state.ct_shim_defaulted);
    json.field("state", g_state.ct_shim_state);
    json.field_or_null("reason", g_state.ct_shim_reason);
    json.field("synthesized", static_cast<int64_t>(rs::canvas_texture_shim().synthesized()));
    json.object_end();
  }
  // Additive (HTR): present only when GRC_HEADLESS_TEXTURE_RELEASE is set.
  if (g_state.htr_env_set) {
    json.key("headless_texture_release");
    htr_fields(&json);
  }
  json.object_end();
  return json.take();
}

// evidence/headless-texture-release.json (HTR): written with the arm decision, so the product can
// assert the state before any texture streams, and again with counters.json; only when
// GRC_HEADLESS_TEXTURE_RELEASE is set.
void emit_headless_texture_release() {
  if (g_state.htr_env_set) {
    JsonWriter json;
    htr_fields(&json);
    emit_load("headless-texture-release.json", json.take());
  }
}

// evidence/canvas-texture-shim.json, written with the arm decision and with counters.json, only
// when the opt-in is set.
void emit_canvas_texture_shim() {
  if (g_state.ct_shim_env_set) {
    emit_load("canvas-texture-shim.json",
         rs::canvas_texture_shim().evidence_json(g_state.ct_shim_state, g_state.ct_shim_reason));
  }
}
#endif

}  // namespace entry_impl

namespace {

#if SCENEWIRE_DEV_PATHS
void write_xform(JsonWriter *json, const std::string &name, const rs2::Xform &xform) {
  json->key(name).array_begin();
  for (float value : xform) {
    json->float32(value);
  }
  json->array_end();
}

void write_geometry(JsonWriter *json, const std::string &name, const rs::RootInfo &info) {
  json->key(name).object_begin();
  json->key("window_size").array_begin();
  json->integer(info.window_size[0]).integer(info.window_size[1]);
  json->array_end();
  json->key("visible_rect").array_begin();
  for (float value : info.visible_rect) {
    json->float32(value);
  }
  json->array_end();
  write_xform(json, "canvas_transform", info.canvas_xform);
  write_xform(json, "final_transform", info.final_transform);
  json->object_end();
}
#endif

}  // namespace

namespace entry_impl {

#if SCENEWIRE_DEV_PATHS
// evidence/root.json (render-stream-root-geometry/1).
std::string root_geometry_json(RootSizePolicy policy, const rs::RootInfo &before,
                               const rs::RootInfo &after, rs2::HostSizeStatus status,
                               bool enforce_called, bool enforce_ok,
                               const std::string &enforce_detail) {
  JsonWriter json;
  json.object_begin();
  json.field("schema", std::string("render-stream-root-geometry/1"));
  json.field("policy", std::string(rs2::to_wire(policy)));
  json.key("logical_size").array_begin();
  json.integer(after.logical_size[0]).integer(after.logical_size[1]);
  json.array_end();
  json.key("stretch").object_begin();
  json.field("mode", std::string(rs::content_scale_mode_name(after.content_scale_mode)));
  json.field("aspect", std::string(rs::content_scale_aspect_name(after.content_scale_aspect)));
  json.field("scale_mode",
             std::string(rs::content_scale_stretch_name(after.content_scale_stretch)));
  json.object_end();
  json.key("content_scale_factor").float32(static_cast<float>(after.content_scale_factor));
  write_geometry(&json, "before", before);
  write_geometry(&json, "after", after);
  json.field("host_size_status", std::string(rs2::to_wire(status)));
  json.key("enforce").object_begin();
  json.field("called", enforce_called);
  json.field("ok", enforce_ok);
  json.field_or_null("detail", enforce_detail);
  json.object_end();
  json.field_or_null("root_query_failed_step", after.ok ? std::string() : after.failed_step);
  // Additive: the root's default canvas-item texture
  // filter and repeat as read at arm, as Viewport scene enums (-1: unread).
  json.key("texture_defaults").object_begin();
  json.field("filter", before.default_texture_filter);
  json.field("repeat", before.default_texture_repeat);
  json.object_end();
  json.object_end();
  return json.take();
}

// TDR (served-at-rest): evidence/at-rest.json at stream end, with an
// evidence directory only. The coding and its counters (rs_payload_rest.h), and a census of what
// the mirror and the served set hold: each distinct GRT1 body once, identity bytes held for coded
// (or never tried) bodies, held and identity bytes.
void census_fields(JsonWriter *json, const rs::RestCensus &c) {
  json->object_begin();
  json->field("bodies", static_cast<int64_t>(c.bodies));
  json->field("coded", static_cast<int64_t>(c.coded));
  json->field("not_smaller", static_cast<int64_t>(c.not_smaller));
  json->field("untried", static_cast<int64_t>(c.untried));
  json->field("recipes", static_cast<int64_t>(c.recipes));
  json->field("preview_bytes", static_cast<int64_t>(c.preview_bytes));
  json->field("identity_bytes_held", static_cast<int64_t>(c.identity_bytes_held));
  json->field("held_bytes", static_cast<int64_t>(c.held_bytes));
  json->field("identity_bytes", static_cast<int64_t>(c.identity_bytes));
  json->field("capacity_slack_bytes", static_cast<int64_t>(c.capacity_slack_bytes));
  json->field("siblings", static_cast<int64_t>(c.siblings));
  json->field("sibling_bytes", static_cast<int64_t>(c.sibling_bytes));
  json->object_end();
}
#endif

// One snapshot for the frame callback at the end of iteration `frame`, shared
// by both sinks. It is copied under the mirror lock (timed) and diffed and
// encoded outside it.
//
// Live (G1c2): the server's events are drained into the hub first, so credit
// that arrived since the last callback is usable now; the hub then gets the
// same published copy when a connection can take a transaction (one snapshot
// copy per frame either way). Without file sinks the snapshot is taken only
// when the hub wants one.
#if SCENEWIRE_DEV_PATHS
// PM1: the mirror's notes of the multimeshes whose
// version moved, as the hook log's `state` lines (each stamped with the frame of the snapshot that
// took it). Taken at every publication so they never accumulate; spelled only for a log that keeps
// its lines.
void multimesh_states_log() {
  if (!rs::mirror_instance().multimesh_options().state_notes) {
    return;
  }
  const std::vector<rs::Mirror::MultimeshStateNote> notes =
      rs::mirror_instance().take_multimesh_states();
  if (notes.empty() || !rs::resource_log().active() || !rs::resource_log().wants_lines()) {
    return;
  }
  rs::TapContext ctx;
  ctx.t_ns = monotonic_ns();
  ctx.main_thread = true;
  for (const rs::Mirror::MultimeshStateNote &note : notes) {
    const rs2::MultimeshEntry &e = note.entry;
    rs::MultimeshState state;
    state.frame = note.frame;
    state.rid = note.rid;
    state.id = e.id;
    state.version = e.version;
    state.instances = e.instances;
    state.format = rs2::to_wire(e.format);
    state.colors = e.colors;
    state.custom = e.custom;
    state.visible = e.visible;
    state.mesh = e.has_mesh ? e.mesh : 0;
    state.status = rs2::to_wire(e.status);
    state.reason = e.status == rs2::MultimeshStatus::Unsupported && e.has_reason
                       ? rs2::to_wire(e.reason)
                       : nullptr;
    state.buffer = note.shadow.get();
    rs::resource_log().multimesh_state(ctx, state);
  }
}
#endif

}  // namespace entry_impl

namespace {

#if SCENEWIRE_DEV_PATHS
// PM5: the particles `state` lines, likewise.
std::string particles_state_json(const rs2::ParticlesEntry &e) {
  rs::MultimeshArgs a;
  const bool freed = e.status == rs2::ParticlesStatus::Freed;
  a.str("status", rs2::to_wire(e.status))
      .str("reason", e.status == rs2::ParticlesStatus::Unsupported && e.has_reason
                         ? rs2::to_wire(e.reason)
                         : nullptr)
      .i64("version", static_cast<int64_t>(e.version))
      .str("mode", e.mode_2d ? "2d" : "3d")
      .boolean("emitting", e.emitting)
      .i64("amount", e.amount)
      .boolean("one_shot", e.one_shot)
      .i64("fixed_fps", e.fixed_fps)
      .boolean("interpolate", e.interpolate)
      .boolean("fractional_delta", e.fractional_delta)
      .boolean("local", e.local)
      .str("draw_order", rs2::particles_draw_order_wire(e.draw_order))
      .str("transform_align", rs2::particles_transform_align_wire(e.transform_align))
      .boolean("trails", e.trails)
      .i64("trail_poses", e.trail_poses)
      .i64("seed", e.seed)
      .i64("restarts", static_cast<int64_t>(e.restarts))
      .i64("emits", static_cast<int64_t>(e.emits))
      .i64("process_requests", static_cast<int64_t>(e.process_requests))
      .id("process_material", freed ? 0 : e.process_material);
  std::string passes = "[";
  for (std::size_t k = 0; !freed && k < e.draw_passes.size(); ++k) {
    passes += k == 0 ? "" : ",";
    passes += e.draw_passes[k] == 0 ? "null" : std::to_string(e.draw_passes[k]);
  }
  passes += "]";
  a.raw("draw_passes", passes).id("subemitter", freed ? 0 : e.subemitter);
  if (freed || e.floats == nullptr) {
    a.raw("floats", "null");
  } else {
    a.floats("floats", e.floats->data(), e.floats->size());
  }
  return a.text().substr(1);  // without the leading comma
}
#endif

}  // namespace

namespace entry_impl {

#if SCENEWIRE_DEV_PATHS
void particles_states_log() {
  if (!rs::mirror_instance().particles_options().state_notes) {
    return;
  }
  const std::vector<rs::Mirror::ParticlesStateNote> notes =
      rs::mirror_instance().take_particles_states();
  if (notes.empty() || !rs::resource_log().active() || !rs::resource_log().wants_lines()) {
    return;
  }
  rs::TapContext ctx;
  ctx.t_ns = monotonic_ns();
  ctx.main_thread = true;
  for (const rs::Mirror::ParticlesStateNote &note : notes) {
    rs::resource_log().particles_state(ctx, note.frame, note.rid, note.entry.id,
                                       particles_state_json(note.entry));
  }
}

// --- LS3: the capture's own threads and sockets, and the disarm's accounting -------------------

// Threads named by the capture (rs-ws-io, grc-net-wt, grc-tex, grc-enc, grc-prev, grc-writer, grc-former,
// grc-teardown), counted by name, and the process total.
void thread_census(JsonWriter *json) {
  const auto census = rs::thread_census();
  if (!census) return;
  if (census->named) {
    const auto &named = *census->named;
    int64_t own = 0;
    json->key("capture_threads").object_begin();
    for (const auto &[name, n] : named) {
      json->field(name, n);
      own += n;
    }
    json->object_end();
    json->field("capture_thread_count", own);
  }
  json->field("threads_total", census->total);
}
#endif

}  // namespace entry_impl

namespace {

#if SCENEWIRE_DEV_PATHS
void fd_census(JsonWriter *json) {
  rs::fd_census(json, [](void *context, const rs::FdCensus &census) {
    auto *out = static_cast<JsonWriter *>(context);
    if (census.fds >= 0) out->field("fds_total", census.fds);
    if (census.sockets >= 0) out->field("sockets", census.sockets);
    if (census.inet_sockets >= 0) out->field("inet_sockets", census.inet_sockets);
    if (census.handles >= 0) out->field("handles_total", census.handles);
#if defined(_WIN32)
    if (census.inet_sockets > 0) {
      out->key("inet_tcp_states").object_begin();
      for (const auto &[state, count] : census.inet_tcp_states) out->field(state, count);
      out->object_end();
    }
#endif
  });
}
#endif

}  // namespace

namespace entry_impl {

#if SCENEWIRE_DEV_PATHS
// What the capture still holds per arm (swap-accounting): every count is 0 after an honest
// disarm but `canvases` (a fresh mirror's root canvas).
void accounting_fields(JsonWriter *json) {
#if defined(_WIN32)
  json->field("platform", std::string("windows"));
#elif defined(__APPLE__)
  json->field("platform", std::string("macos"));
#else
  json->field("platform", std::string("linux"));
#endif
  const rs::MirrorStats m = rs::mirror_stats();
  json->key("mirror").object_begin();
  json->field("items", static_cast<int64_t>(m.live_items));
  json->field("canvases", static_cast<int64_t>(m.live_canvases));
  json->field("textures", static_cast<int64_t>(m.live_textures));
  json->field("meshes", static_cast<int64_t>(m.live_meshes));
  json->field("recover_index", static_cast<int64_t>(m.recover_index));
  json->field("texture_payload_bytes", static_cast<int64_t>(m.texture_payload_bytes));
  json->field("mesh_payload_bytes", static_cast<int64_t>(m.mesh_payload_bytes));
  {
    std::unordered_set<const void *> seen;
    rs::RestCensus held;
    rs::mirror_instance().at_rest_census(&held, &seen);
    json->field("held_bytes", static_cast<int64_t>(held.held_bytes));
  }
  json->object_end();
  int64_t served_bytes = 0;
  int64_t served_sets = g_live.served != nullptr ? 1 : 0;
  if (g_live.served != nullptr) served_bytes += static_cast<int64_t>(g_live.served->retained_bytes());
  for (const auto &kept : g_rearm.kept_served) {
    served_bytes += static_cast<int64_t>(kept->retained_bytes());
    ++served_sets;
  }
  json->field("served_sets", served_sets);
  json->field("served_bytes", served_bytes);
  json->field("warm_cache_bytes", static_cast<int64_t>(rs::adopt_warm_cache_bytes()));
  json->field("warm_entries", static_cast<int64_t>(rs::adopt_warm_entries_held()));
  const auto hold = rs::registry_hold_stats();
  json->field("hold_entries", static_cast<int64_t>(hold.live.entries));
  json->field("hold_bytes", static_cast<int64_t>(hold.live.bytes));
  json->field("texture_workers_running", rs::texture_worker_pool().running());
  json->field("encode_workers_running", rs::texture_encode_pool().running());
  json->field("hubs", static_cast<int64_t>((g_live.hub != nullptr ? 1 : 0) + g_rearm.kept_hubs.size()));
  json->field("carrier_sets",
              static_cast<int64_t>((g_live.carriers != nullptr ? 1 : 0) + g_rearm.kept_carriers.size()));
  json->field("track_hub", g_live.tracks != nullptr);
  json->field("writer_joined", g_stream.writer == nullptr);
  json->field("publisher", g_stream.publisher != nullptr);
  json->field("resource_log_held", static_cast<int64_t>(rs::resource_log().held()));
  json->field("mesh_buffers", static_cast<int64_t>(hooks_mesh_buffers_held()));
  json->field("reload_sources_held", static_cast<int64_t>(rs::adopt_reload_sources_held()));
  json->field("adopt_held", static_cast<int64_t>(rs::adopt_held()));
  json->key("item_meta").object_begin();
  json->field("host_held", static_cast<int64_t>(g_meta.host.held()));
  json->field("filter_watches", static_cast<int64_t>(rs::filter_watch_count()));
  json->field("calls_while_off", static_cast<int64_t>(rs::filter_calls_while_off()));
  json->object_end();
  json->field("rss_bytes", static_cast<int64_t>(read_rss_bytes()));
  // RssAnon (the heap: what a leak holds) apart from RssFile (mapped code and data pages the arm
  // touched, the extension's and the net module's included) and RssShmem.
  rs::rss_split(json, [](void *context, const char *name, int64_t bytes) {
    static_cast<JsonWriter *>(context)->field(name, bytes);
  });
#if defined(_WIN32) || defined(__APPLE__)
  if (const auto bytes = rs::private_bytes()) {
    json->field("private_bytes", static_cast<int64_t>(*bytes));
  }
#endif
#if defined(_WIN32)
  if (const auto tsc = rs::tsc_info()) {
    json->field("tsc_invariant", tsc->invariant);
    json->field("tsc_hz", static_cast<int64_t>(tsc->hz));
  }
#endif
  thread_census(json);
  fd_census(json);
  // Test-only allocator evidence: separate live allocations from free arena pages and mmap.
  if (env_string("GRC_TEST_MEMORY_ACCOUNTING") == "1") {
#if defined(_WIN32) || defined(__APPLE__)
    if (const auto heap = rs::process_heap()) {
      json->key("process_heap").object_begin();
      auto allocated = heap->allocated;
#ifdef GRC_HEAP_ACCOUNTING
      // HeapSummary covers only the process heap. Include capture's live C++
      // blocks in allocated_bytes, leaving committed_bytes process-heap only.
      allocated += grc_heap_allocated_bytes();
#endif
      json->field("allocated_bytes", static_cast<int64_t>(allocated));
      json->field("committed_bytes", static_cast<int64_t>(heap->committed));
      json->object_end();
    }
#endif
    const auto heap = rs::heap_stats();
    if (heap) {
      json->key("malloc").object_begin();
      json->field("uordblks", static_cast<int64_t>(heap->uordblks));
      json->field("fordblks", static_cast<int64_t>(heap->fordblks));
      json->field("hblkhd", static_cast<int64_t>(heap->hblkhd));
      json->field("arena", static_cast<int64_t>(heap->arena));
      json->field("keepcost", static_cast<int64_t>(heap->keepcost));
      json->object_end();
    }
    const auto registry = rs::registry_stats();
    json->key("registry").object_begin();
    json->field("entries", static_cast<int64_t>(registry.entries));
    json->field("bytes_estimate", static_cast<int64_t>(registry.bytes_estimate));
    json->field("entry_bytes", static_cast<int64_t>(registry.entry_bytes));
    json->field("material_params", static_cast<int64_t>(registry.material_params));
    json->field("material_payload_bytes", static_cast<int64_t>(registry.material_payload_bytes));
    json->object_end();
    json->field("store", g_stream.store != nullptr);
    json->field("net_module", g_live.net_module != nullptr);
  }
}
#endif

}  // namespace entry_impl

}  // namespace grc
