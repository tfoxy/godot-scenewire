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

#if SCENEWIRE_DEV_PATHS
// --- perf instrumentation --------------------------

// Writes one evidence/perf-timeline.jsonl line the first time this is called in a new whole
// second since arm (so at most one line per second, however often the frame callback runs).
void perf_timeline_tick(uint64_t now_ns) {
  if (!g_state.evidence_ready || g_perf.arm_ns == 0 || now_ns < g_perf.arm_ns) {
    return;
  }
  const int64_t second = static_cast<int64_t>((now_ns - g_perf.arm_ns) / 1000000000ull);
  if (second <= g_perf.timeline_last_second) {
    return;
  }
  g_perf.timeline_last_second = second;
  if (g_perf.timeline_file == nullptr) {
    g_perf.timeline_path = path_join(g_state.evidence_dir, "perf-timeline.jsonl");
    g_perf.timeline_file = grc::rs::open_file(g_perf.timeline_path, "w");
    if (g_perf.timeline_file == nullptr) {
      log_line("perf: cannot open " + g_perf.timeline_path);
      return;
    }
    g_perf.timeline_bytes = 0;
    if (!env_non_negative("GRC_PERF_TIMELINE_MAX_BYTES", 0, &g_perf.timeline_max_bytes)) {
      g_perf.timeline_max_bytes = 0;  // malformed: stay unbounded rather than fail a stream
    }
  }
  if (g_perf.timeline_max_bytes > 0 && g_perf.timeline_bytes >= g_perf.timeline_max_bytes / 2) {
    std::fclose(g_perf.timeline_file);
    grc::rs::replace_file(g_perf.timeline_path, (g_perf.timeline_path + ".1"));
    g_perf.timeline_file = grc::rs::open_file(g_perf.timeline_path, "w");
    g_perf.timeline_bytes = 0;
    if (g_perf.timeline_file == nullptr) {
      log_line("perf: cannot reopen " + g_perf.timeline_path);
      return;
    }
  }
  // A compact one-line-per-record JSON builder: JsonWriter pretty-prints across several lines,
  // which would break the jsonl contract (one JSON object per line), so this stays a plain
  // string build, as rs_live.cpp's own per-connection log lines do.
  //
  // mirror_stats()'s live table sizes and the
  // served resources' current (not max) retained count/bytes, so a soak's checker can compare a
  // window's first third against its last third -- the hook log is off for a soak (GRC_HOOK_LOG),
  // so this 1 Hz tick is the only host-side time series available for a long-running leg.
  const rs::MirrorStats mirror_stats_now = rs::mirror_stats();
  const std::uint64_t served_retained = g_live.served != nullptr ? g_live.served->retained() : 0;
  const std::uint64_t served_retained_bytes =
      g_live.served != nullptr ? g_live.served->retained_bytes() : 0;
  std::string line = "{\"t_us\":" + std::to_string(now_ns / 1000) +
                     ",\"frame\":" + std::to_string(g_state.frames_total) +
                     ",\"rss_bytes\":" + std::to_string(read_rss_bytes()) +
                     ",\"mirror_items\":" + std::to_string(mirror_stats_now.live_items) +
                     ",\"mirror_textures\":" + std::to_string(mirror_stats_now.live_textures) +
                     ",\"mirror_meshes\":" + std::to_string(mirror_stats_now.live_meshes) +
                     ",\"mirror_materials\":" + std::to_string(mirror_stats_now.live_materials) +
                     ",\"host_retained\":" + std::to_string(served_retained) +
                     ",\"host_retained_bytes\":" + std::to_string(served_retained_bytes) +
                     ",\"connections\":[";
  if (g_live.hub != nullptr) {
    bool first = true;
    for (const rs2::ConnectionSummary &s : g_live.hub->summaries(false)) {
      if (!first) {
        line += ",";
      }
      first = false;
      line += "{\"connection\":" + std::to_string(s.connection) +
              ",\"sent\":" + std::to_string(s.sent) +
              ",\"credits\":" + std::to_string(s.credits) +
              ",\"coalesced\":" + std::to_string(s.coalesced) +
              ",\"ticks_credit_blocked\":" + std::to_string(s.ticks_credit_blocked) +
              ",\"max_pending_age_us\":" + std::to_string(s.max_pending_age_us) +
              ",\"bytes_sent\":" + std::to_string(s.bytes_sent) +
              // G6c: the ack counts per stage (host clock), so Q7d's received/applied/submitted
              // rates come from the measured window, the queue high-water marks so far, and the
              // credit round trip's running totals (a window's mean RTT, in us and host frames).
              ",\"acks\":[" + std::to_string(s.acks[0]) + "," + std::to_string(s.acks[1]) + "," +
              std::to_string(s.acks[2]) + "]" +
              ",\"w_eff\":" + std::to_string(s.w_eff) +
              ",\"srtt_us\":" + std::to_string(s.srtt_us) +
              ",\"max_in_flight\":" + std::to_string(s.max_in_flight) +
              ",\"max_queued_bytes\":" + std::to_string(s.max_queued_bytes) +
              ",\"credit_rtt_count\":" + std::to_string(s.credit_rtt_count) +
              ",\"credit_rtt_sum_us\":" + std::to_string(s.credit_rtt_sum_us) +
              ",\"credit_rtt_frames_sum\":" + std::to_string(s.credit_rtt_frames_sum) +
              // G6s (Q7e "soak-inline"): this connection's carried-hash set size, read fresh
              // each tick (Hub::summaries()). The soak fixture only adds carried hashes, so the check measures
              // how fast the set grows.
              ",\"carried_size\":" + std::to_string(s.carried_size) +
              // P3-SP: transactions re-stamped from another connection's encode (shared
              // publication); 0 for a lone connection.
              ",\"shared_sends\":" + std::to_string(s.shared_sends) +
              // A windowed connection's grant (credit capacity is w / RTT); absent at 1.
              (s.credit_window > 1 ? ",\"credit_window\":" + std::to_string(s.credit_window)
                                   : std::string()) +
              "}";
    }
  }
  line += "]";
  if (g_stream.basis) {
    const auto basis = rs::texture_delivery_basis_stats();
    const auto live_basis = rs::mirror_instance().live_basis_stats();
    const std::string codec = rs::generated_codec_name(g_stream.basis_config.codec);
    line += ",\"basis\":{\"encodes_submitted\":" + std::to_string(basis.encodes_submitted) +
            ",\"encodes_run\":" + std::to_string(basis.encodes_run) +
            ",\"" + codec + "_built\":" + std::to_string(basis.built) +
            ",\"" + codec + "_demand_skips\":" + std::to_string(live_basis.skipped) +
            ",\"" + codec + "_demand_reactivations\":" + std::to_string(live_basis.reactivated) +
            ",\"cache_hits\":" + std::to_string(basis.cache_hits);
    if (g_stream.basis_config.codec == rs::GeneratedCodec::Astc) {
      line += ",\"cache_misses\":" + std::to_string(basis.cache_misses) +
              ",\"astc4096_built\":" + std::to_string(basis.reduced.built) +
              ",\"astc4096_encodes_run\":" + std::to_string(basis.reduced.encodes_run) +
              ",\"astc_pending_published\":" + std::to_string(live_basis.pending_published) +
              ",\"astc_pending_settled\":" + std::to_string(live_basis.pending_settled) +
              ",\"astc_pending_fallback\":" + std::to_string(live_basis.pending_fallback) +
              ",\"queue_us_total\":" + std::to_string(basis.queue_ns_total / 1000) +
              ",\"encode_us_total\":" + std::to_string(basis.encode_ns_total / 1000);
    }
    line += "}";
  }
  line += "}";
  std::fwrite(line.data(), 1, line.size(), g_perf.timeline_file);
  std::fputc('\n', g_perf.timeline_file);
  std::fflush(g_perf.timeline_file);
  g_perf.timeline_bytes += line.size() + 1;
}
#endif

}  // namespace entry_impl

namespace {

#if SCENEWIRE_DEV_PATHS
// render-stream-capture-perf/1 (Q3d), written at disarm and shutdown.
std::string perf_json() {
  JsonWriter json;
  json.object_begin();
  json.field("schema", std::string("render-stream-capture-perf/1"));
  json.key("histograms").object_begin();
  json.key("frame_interval_us");
  g_perf.frame_interval_us.write_json(&json);
  json.key("frame_callback_us");
  g_perf.frame_callback_us.write_json(&json);
  json.key("snapshot_us");
  g_perf.snapshot_us.write_json(&json);
  // Always present, even with no live connection (an empty histogram, not a missing key): these
  // are Hub-owned costs with nothing to report when there is no Hub, which is itself informative
  // (count 0), not the same as "this stage was never wired" (unavailable_stages, below).
  const Histogram kEmpty;
  json.key("diff_us");
  (g_live.hub != nullptr ? g_live.hub->diff_histogram() : kEmpty).write_json(&json);
  json.key("encode_us");
  (g_live.hub != nullptr ? g_live.hub->encode_histogram() : kEmpty).write_json(&json);
  json.key("enqueue_us");
  (g_live.hub != nullptr ? g_live.hub->enqueue_histogram() : kEmpty).write_json(&json);
  json.key("credit_rtt_us").object_begin();
  json.key("applied");
  (g_live.hub != nullptr ? g_live.hub->credit_rtt_histogram(rs2::AckStage::Applied) : kEmpty)
      .write_json(&json);
  json.key("submitted");
  (g_live.hub != nullptr ? g_live.hub->credit_rtt_histogram(rs2::AckStage::Submitted) : kEmpty)
      .write_json(&json);
  json.object_end();
  json.key("staleness_us").object_begin();
  json.key("applied");
  (g_live.hub != nullptr ? g_live.hub->staleness_histogram(rs2::AckStage::Applied) : kEmpty)
      .write_json(&json);
  json.key("submitted");
  (g_live.hub != nullptr ? g_live.hub->staleness_histogram(rs2::AckStage::Submitted) : kEmpty)
      .write_json(&json);
  json.object_end();
  json.object_end();  // histograms
  // D9 "declared, never guessed": every Q3d stage this increment did not wire (it would need
  // rs_resource_store.cpp, rs_texture_payload.cpp, rs_mesh_payload.cpp, rs_shader_payload.cpp,
  // rs_variant.cpp or rs_ws.cpp -- none in G6r's file list) is named here with why, rather than
  // silently missing from `histograms`.
  json.key("unavailable_stages").array_begin();
  static const struct {
    const char *stage;
    const char *needs;
  } kUnavailable[] = {
      {"store_write_us", "rs_resource_store.cpp"},
      {"texture_copy_us", "rs_texture_payload.cpp"},
      {"texture_hash_us", "rs_texture_payload.cpp"},
      {"mesh_copy_us", "rs_mesh_payload.cpp"},
      {"mesh_hash_us", "rs_mesh_payload.cpp"},
      {"shader_copy_us", "rs_shader_payload.cpp"},
      {"shader_hash_us", "rs_shader_payload.cpp"},
      {"param_decode_us", "rs_variant.cpp"},
      {"http_serve_us", "rs_ws.cpp (I/O thread)"},
  };
  for (const auto &u : kUnavailable) {
    json.object_begin();
    json.field("stage", std::string(u.stage));
    json.field("reason",
               std::string("not wired by G6r: needs ") + u.needs + ", out of its file list");
    json.object_end();
  }
  json.array_end();
  json.key("cpu").object_begin();
  const int64_t main_us = g_perf.main_thread_clock.elapsed_us();
  if (main_us >= 0) {
    json.field("main_thread_us", main_us);
  } else {
    json.field_null("main_thread_us");
  }
  // The I/O thread's own CPU time would need a handle rs_ws.h does not expose; out of scope.
  json.field_null("io_thread_us");
  json.object_end();
  json.key("connections").array_begin();
  if (g_live.hub != nullptr) {
    for (const rs2::ConnectionSummary &s : g_live.hub->summaries()) {
      json.object_begin();
      json.field("connection", static_cast<int64_t>(s.connection));
      json.field("ticks_due", static_cast<int64_t>(s.ticks_due));
      json.field("ticks_sent", static_cast<int64_t>(s.ticks_sent));
      json.field("ticks_credit_blocked", static_cast<int64_t>(s.ticks_credit_blocked));
      json.field("frames_rate_idle", static_cast<int64_t>(s.frames_rate_idle));
      json.object_end();
    }
  }
  json.array_end();
  json.object_end();
  return json.take();
}
#endif

}  // namespace

namespace entry_impl {

#if SCENEWIRE_DEV_PATHS
void perf_finish() {
  if (g_state.evidence_ready) {
    emit("perf.json", perf_json());
  }
  if (g_perf.timeline_file != nullptr) {
    std::fclose(g_perf.timeline_file);
    g_perf.timeline_file = nullptr;
  }
}

// LS3 (D2): GRC_SWAP_CYCLE's driver and its per-phase samples (evidence/swap-cycle.jsonl, one line
// at the end of every phase: the swap-cycle-* checks' input).
void swap_cycle_sample(const char *phase) {
  const uint64_t frames = g_state.frames_total - g_swap.phase_frame;
  JsonWriter json;
  json.object_begin();
  json.field("cycle", static_cast<int64_t>(g_swap.done));
  json.field("phase", std::string(phase));
  json.field("control", g_swap.control);
  json.field("arm_index", static_cast<int64_t>(g_rearm.arm_index));
  json.field("start_frame", static_cast<int64_t>(g_swap.phase_frame));
  json.field("end_frame", static_cast<int64_t>(g_state.frames_total));
  json.field("process_frame", static_cast<int64_t>(rs::adopt_engine_process_frames()));
  json.field("frames", static_cast<int64_t>(frames));
  const int64_t cpu_ns = g_perf.main_thread_clock.ns_since(g_swap.phase_cpu_mark);
  // Nanoseconds a frame, integers (the checkers divide): the main thread's CPU over the phase and
  // the capture's own frame callbacks.
  json.key("main_cpu_ns_per_frame");
  if (cpu_ns < 0) json.null();
  else json.integer(frames != 0 ? cpu_ns / static_cast<int64_t>(frames) : 0);
  json.field("callback_ns_per_frame",
             g_swap.phase_callbacks != 0
                 ? static_cast<int64_t>(g_swap.phase_callback_ns / g_swap.phase_callbacks)
                 : int64_t{0});
  json.field("t_ns", static_cast<int64_t>(monotonic_ns()));
  accounting_fields(&json);
  json.object_end();
  if (g_state.evidence_ready) {
    if (env_string("GRC_TEST_MEMORY_ACCOUNTING") == "1") {
      const std::string prefix = path_join(g_rearm.evidence_root,
          "memory-" + std::to_string(g_swap.done) + "-" + phase);
      rs::dump_memory_info(prefix);
    }
    const std::string path = path_join(g_rearm.evidence_root, "swap-cycle.jsonl");
    if (std::FILE *f = grc::rs::open_file(path, "a")) {
      // One line: the writer's newlines and their indentation dropped (no string holds a newline).
      std::string line;
      bool indent = false;
      for (const char c : json.take()) {
        if (c == '\n') {
          indent = true;
        } else if (!(indent && c == ' ')) {
          indent = false;
          line += c;
        }
      }
      line += '\n';
      std::fwrite(line.data(), 1, line.size(), f);
      std::fclose(f);
    }
  }
}
#endif

}  // namespace entry_impl

}  // namespace grc
