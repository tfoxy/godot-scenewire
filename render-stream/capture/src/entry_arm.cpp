#include "rs_platform.h"
#include "rs_dev_paths.h"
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
#include "rs_audio_cue.h"
#include "calib.h"
#include "calib_live.h"
#include "hooks.h"
#include "iface.h"
#include "report.h"
#include "rs_adopt.h"
#include "rs_canvas_texture_shim.h"
#include "rs_particles_shim.h"
#include "rs_skeleton_shim.h"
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

namespace {

bool rearm_fault(const char *kind) { return g_rearm.fault == kind; }

#if SCENEWIRE_DEV_PATHS
std::string fingerprint_json() {
  const ProcessFingerprint &fp = g_state.fp;
  JsonWriter json;
  json.object_begin();
  json.field("fingerprint_hash_count", static_cast<int64_t>(g_state.fingerprint_hash_count));
  json.field("fingerprint_ns", static_cast<int64_t>(g_state.fingerprint_ns));
  json.field("fingerprint_async", g_state.fingerprint_async);
  json.key("identity_ready_ms").float64(g_state.identity_ready_ms);
  json.field("identity_wait_frames", static_cast<int64_t>(g_state.identity_wait_frames));
  json.field("requests_queued_on_identity", static_cast<int64_t>(g_state.requests_queued_on_identity));
  json.field("exe_path", fp.exe_path);
  json.field("version_string", fp.version_string);
  json.field("sha256", fp.exe_sha256);
  json.field_or_null("build_id", fp.build_id);
  json.field("pie", fp.pie);
  json.field_hex("load_bias", fp.load_bias);
  json.field_hex("live_vptr", g_state.facts.live_vptr);
  json.field_hex("expected_vptr", g_state.facts.expected_vptr);
  json.field_hex("singleton", reinterpret_cast<uint64_t>(g_state.facts.singleton));
  json.field_hex("abstract_address_point", g_state.facts.abstract_address_point);
  json.field_hex("pure_placeholder", g_state.facts.pure_placeholder);
  json.field("pid", static_cast<int64_t>(fp.pid));
  json.key("exe_maps").array_begin();
  for (const std::string &line : fp.exe_maps) {
    json.string(line);
  }
  json.array_end();
  json.object_end();
  return json.take();
}

std::string calibration_check_json() {
  JsonWriter json;
  json.object_begin();
  json.field("calibration_path", g_state.calibration_path);
  json.field("calibration_source", g_state.calibration_source);
  if (g_state.calibration_source == "derived") {
    json.field("abi_table_path", g_state.abi_table_path);
    json.field("derive_census", std::string("not-run"));
    json.field_or_null("derive_error", g_state.derive_error);
  }
  json.field("mode", g_state.mode);
  json.field("schema", g_state.calib.schema);
  const EngineProfile *profile =
      engine_profile_for_identity(g_state.fp.version_string, g_state.fp.build_id,
                                  g_state.fp.platform);
  json.field_or_null("engine_profile", profile ? std::string(profile->id) : std::string());
  json.field("object_prefix", g_state.calib.object_prefix);
  json.field("slot_count", g_state.calib.slot_count);
  json.field("anchors_total", g_state.calib.anchors_total);
  json.key("checks").array_begin();
  for (const CheckResult &check : g_state.checks) {
    json.object_begin();
    json.field("name", check.name);
    json.field("ok", check.ok);
    json.field("detail", check.detail);
    json.object_end();
  }
  json.array_end();
  json.object_end();
  return json.take();
}

std::string disarm_json() {
  JsonWriter json;
  json.object_begin();
  json.field("disarmed", g_state.disarmed);
  json.field("vptr_was_shadow", g_state.disarm_was_shadow);
  json.field("vptr_restored", g_state.disarm_restored);
  // LS3: the table the disarm published (standby while the registry records, so a re-arm adopts
  // what it saw; the engine's otherwise).
  json.field("table", g_state.disarm_table);
  json.field("frame", g_state.disarm_frame);
  json.object_end();
  return json.take();
}
#endif

void collect_environment_description() {
  // Only read-only, well-identified ClassDB methods: never an unidentified slot.
  g_state.display_server = singleton_string("DisplayServer", "DisplayServer", "get_name",
                                            201670096LL);
  g_state.rendering_driver = singleton_string("RenderingServer", "RenderingServer",
                                              "get_current_rendering_driver_name", 201670096LL);
  g_state.rendering_method = singleton_string("RenderingServer", "RenderingServer",
                                              "get_current_rendering_method", 201670096LL);
}

}  // namespace

namespace entry_impl {

cap::Value::Object api_arm_info() {
  const auto &a = g_stream.adopt_stats;
  std::string cert;
  if (g_live.carriers && g_live.carriers->started(live::kCarrierWt)) {
    cert = g_live.carriers->carrier(live::kCarrierWt)->info().cert_sha256;
  }
  cap::Value::Object info{{"arm_index", std::int64_t(g_api->arm_count())}, {"session_id", g_api_arm.session_id},
      {"listen", g_live.port > 0 ? g_live.address + ":" + std::to_string(g_live.port) : ""},
      {"token", g_api_arm.token}, {"wt_cert_hash", cert}, {"root_size", g_api_arm.root_size},
      {"shader_mode", g_stream.shader_policy == rs2::ShaderPolicy::ParametersOnly
                          ? "parametersOnly" : rs2::to_wire(g_stream.shader_policy)},
      {"stream_version", g_api_arm.stream_version}, {"arm_ms", g_api_arm.ms},
      {"arm_frame", std::int64_t(g_api_arm.frame)},
      {"fingerprint_hash_count", std::int64_t(g_state.fingerprint_hash_count)},
      {"fingerprint_ns", std::int64_t(g_state.fingerprint_ns)},
      {"fingerprint_async", g_state.fingerprint_async},
      {"identity_ready_ms", g_state.identity_ready_ms},
      {"identity_wait_frames", std::int64_t(g_state.identity_wait_frames)},
      {"requests_queued_on_identity", std::int64_t(g_state.requests_queued_on_identity)},
      {"adopted", cap::Value::Object{{"canvases", std::int64_t(a.canvases)},
          {"layers", std::int64_t(a.layers)}, {"items", std::int64_t(a.items)},
          {"materials", std::int64_t(a.materials)}, {"lights", std::int64_t(a.lights)}}}};
  if (g_api_arm.capture_frames) info["capture_frames"] = true;
  return info;
}

}  // namespace entry_impl

namespace {

// The derived record is reusable calibration data. Keep it at the load's evidence root.
void write_derived_calibration() {
  constexpr const char *name = "derived-calibration.json";
  if (g_state.evidence_ready) {
    const std::string path = path_join(g_rearm.evidence_root, name);
    if (!write_file(path, g_state.derived_record)) {
      log_line("could not write " + path);
    }
#if SCENEWIRE_DEV_PATHS
  } else {
    log_line(std::string("evidence ") + name + " " + g_state.derived_record);
#endif
  }
}

}  // namespace

namespace entry_impl {

void decide(const std::string &status, const std::string &reason) {
  if (g_state.identity_ready_ms == 0 && g_identity_load_ns != 0) {
    g_state.identity_ready_ms = (rs::warm_now_ns() - g_identity_load_ns) / 1e6;
    g_state.identity_wait_frames = g_state.frames_total - g_state.identity_start_frame;
  }
  if (g_api) {
    if (status == "standby") g_api->loaded(cap::State::Standby, reason);
    else if (status == "refused") g_api->loaded(cap::State::Refused, reason);
    else if (status == "armed") g_api->loaded(cap::State::Armed, reason);
    if (g_api->identity_waiting() && !g_state.identity_pending) {
      g_api->identity_complete(status != "refused", reason);
      g_state.api_pending_arm = g_api->arm_pending();
    }
  }
  g_state.status = status;
  g_state.reason = reason;
  g_state.decided = true;
  if (!g_state.derived_record.empty()) {
    write_derived_calibration();
  }
#if SCENEWIRE_DEV_PATHS
  emit_load("calibration-check.json", calibration_check_json());
  emit_load("fingerprint.json", fingerprint_json());
  emit_load("result.json", result_json());
#endif
  log_line("decision: " + status + (reason.empty() ? "" : " (" + reason + ")") +
           " vptr_written=" + (g_state.vptr_written ? "true" : "false"));
}

void refuse(const std::string &reason) { decide("refused", reason); }

bool check_stream_version() {
  std::string error;
  if (rs::validate_stream_version(rs::env("GRC_STREAM_VERSION"), &error)) return true;
  log_line(error);
  refuse("stream-version-invalid");
  return false;
}

void fill_capture_session_viewport(rs2::Session &session, const rs::RootInfo &root, RootSizePolicy policy,
                                   const int32_t presentation_size[2],
                                   rs2::HostSizeStatus host_status) {
  if (!rs::fill_session_viewport(session, root, policy, presentation_size, host_status)) {
    log_line("root size: content scale enum out of range (mode=" +
             std::to_string(root.content_scale_mode) +
             " aspect=" + std::to_string(root.content_scale_aspect) +
             " stretch=" + std::to_string(root.content_scale_stretch) + ")");
  }
  if (g_rearm.canvas2d) {
    // canvas2d: the session states the root view as the first transaction will, a recorded setter
    // call on the root included.
    rs::Mirror &mirror = rs::mirror_instance();
    mirror.set_root_view_start(root.canvas_cull_mask, root.snap_2d_transforms,
                               root.snap_2d_vertices);
    note_root_clear_color(root.clear_color);
    const rs2::RootView view = mirror.root_view();
    session.viewport.canvas_cull_mask = view.canvas_cull_mask;
    session.viewport.snap_2d = {view.snap_2d_transforms, view.snap_2d_vertices};
    session.clear_color = view.clear_color;
  }
}

std::string api_arm_failure() {
  if (g_live.status == "failed") return "listen-bind";
  if (g_live.status == "listening" && !g_live.listen.empty() &&
      (g_live.carriers == nullptr || !g_live.carriers->started(live::kCarrierWs) ||
       g_live.port == 0)) return "listen-bind";
  if (g_live.status == "refused") return "listen-refused";
  if (g_stream.status == "off") return "no-sink";
  if (g_stream.status == "open-failed") return "stream-open-failed";
  return "stream-refused";
}

// The engine consumes these arguments before exposing the rest to scripts.
// A command-line choice overrides the project, up to the game argument separator.
static bool separate_render_thread() {
  std::ifstream cmdline("/proc/self/cmdline", std::ios::binary);
  std::string arg, mode;
  std::getline(cmdline, arg, '\0');  // executable
  while (std::getline(cmdline, arg, '\0') && arg != "--" && arg != "++") {
    if (arg == "--render-thread") std::getline(cmdline, mode, '\0');
  }
  return mode.empty() ? rs::project_render_thread_separate() : mode == "separate";
}

// Runs the full check pipeline, and arms when asked to. `phase` names the
// callback it runs from, for the log. Returns true once a decision was made.
bool attempt(const char *phase) {
  const std::string skeleton_mode =
      g_rearm.canvas2d >= 2 ? env_string("GRC_HEADLESS_SKELETONS") : "";
  if (g_state.identity_pending) return false;
  if (g_state.decided) {
    return true;
  }
  // LS0: a deferred arm's retries (hooks patched, defer frame not reached) log nothing; the first
  // attempt, the deferral and the arm itself are each one line.
  const bool deferred_retry = g_state.hooks_patched && g_state.defer_arm_frames != 0 &&
                              g_state.frames_total < g_state.defer_arm_frames;
  if (!deferred_retry) {
    log_line(std::string("attempting at ") + phase + " in mode " + g_state.mode);
  }
#if SCENEWIRE_DEV_PATHS
  if (!g_state.validation_log_error.empty()) {
    refuse("invalid-validation-log");
    return true;
  }
#endif

  // LATE-SPINE: the checks run once, before the vtable is patched; a deferred arm's later
  // attempts re-run the slot-mask/behaviour checks on the now-patched vtable and would refuse.
  if (!g_state.hooks_patched) {
  if (!g_iface.complete) {
    refuse("interface-incomplete");
    return true;
  }
  if (!g_state.identity_checked) {
  const bool derived = g_state.calibration_source == "derived";
  DerivePhaseTimes derive_times;
  uint64_t slot_mask_ns = 0, behaviour_ns = 0, worker_scan_ns = 0;
  const auto log_derive_times = [&] {
    if (!derived) return;
    std::printf("[grc] derive: identity %.3f reader %.3f singleton %.3f typeinfo %.3f "
                "abstract %.3f slots %.3f anchors %.3f slot_mask %.3f behaviour %.3f worker_scan %.3f ms; "
                "readonly %llu ranges %llu bytes; readable %llu ranges\n",
                derive_times.identity_ns / 1e6, derive_times.reader_ns / 1e6,
                derive_times.singleton_ns / 1e6, derive_times.typeinfo_ns / 1e6,
                derive_times.abstract_ns / 1e6, derive_times.slots_ns / 1e6,
                derive_times.anchors_ns / 1e6, slot_mask_ns / 1e6, behaviour_ns / 1e6,
                worker_scan_ns / 1e6,
                static_cast<unsigned long long>(derive_times.readonly_range_count),
                static_cast<unsigned long long>(derive_times.readonly_bytes),
                static_cast<unsigned long long>(derive_times.readable_range_count));
    std::fflush(stdout);
  };
  if (g_state.calibration_path.empty() && !derived) {
    refuse("no-calibration");
    return true;
  }
  std::string error;
  if (!derived && !load_calibration(g_state.calibration_path, &g_state.calib, &error)) {
    log_line("calibration: " + error);
    // An absent or unreadable record and a malformed one are different
    // failures; both refuse.
    refuse(error.compare(0, 11, "cannot read") == 0 ? "no-calibration" : "invalid-calibration");
    return true;
  }
  bool fingerprint_ok = g_state.fingerprint_error.empty();
  error = g_state.fingerprint_error;
  if (g_state.fingerprint_hash_count == 0) {
    const auto start = rs::warm_now_ns();
    ++g_state.fingerprint_hash_count;
    fingerprint_ok = collect_fingerprint(&g_state.fp, &error, g_state.mode == "detached");
    if (fingerprint_ok && async_identity_digest(g_state.fp.platform, g_state.mode)) {
      g_state.fingerprint_async = true;
      g_state.identity_start_frame = g_state.frames_total;
      if (!g_identity_event.prepare(g_identity_digest, [] {
            ImageDigestResult result;
            if (!g_identity_digest.result(&result)) return;
            g_state.identity_pending = false;
            g_state.fingerprint_ns = result.ns;
            resolve_windows_image_digest(&g_state.fp, result, &g_state.fingerprint_error);
            attempt("identity");
          })) {
        error = "identity completion event unavailable";
        fingerprint_ok = false;
      } else {
        g_state.identity_pending = true;
        g_api->wait_for_identity(g_state.mode == "detached");
        try {
          const auto path = g_state.fp.exe_path;
          const auto fp = g_state.fp;
          AbiTable table;
          std::string table_error;
          const bool table_ok = !derived || load_abi_table(g_state.abi_table_path, &table, &table_error);
          uint64_t vptr = 0, singleton_ns = 0;
          bool singleton_present = false;
          if (derived) {
            const auto singleton_start = rs::warm_now_ns();
            void *singleton = singleton_object("RenderingServer");
            singleton_present = singleton != nullptr;
            if (singleton) std::memcpy(&vptr, singleton, sizeof(vptr));
            singleton_ns = rs::warm_now_ns() - singleton_start;
          }
          g_identity_digest.start(g_state.fp.platform, g_state.mode,
                                  [path, derived, fp, table, table_ok, table_error,
                                   vptr, singleton_present, singleton_ns] {
            const auto start = rs::warm_now_ns();
            auto result = compute_windows_image_digest(path, derived);
            std::printf("[grc] fingerprint: image hash %.3f ms over %llu bytes (worker)\n",
                        (rs::warm_now_ns() - start) / 1e6,
                        static_cast<unsigned long long>(result.bytes));
            std::fflush(stdout);
            if (derived) {
              const auto scan_start = rs::warm_now_ns();
              result.derive_table = table;
              result.derive_table_ok = table_ok;
              result.derive_abi_error = table_error;
              result.derive_vptr = vptr;
              result.derive_singleton_present = singleton_present;
              DerivePhaseTimes times;
              times.singleton_ns = singleton_ns;
              if (result.ok && table_ok && vptr && !g_identity_digest.stopped()) {
                auto copy = fp;
                std::string error;
                if (resolve_windows_image_digest(&copy, result, &error)) {
                  Calibration identity;
                  std::vector<CheckResult> checks;
                  auto phase_start = rs::warm_now_ns();
                  const bool identity_ok = derive_live_identity(copy, true, &identity, &checks, &error);
                  times.identity_ns = rs::warm_now_ns() - phase_start;
                  auto &scan = result.scan;
                  scan.attempted = true;
                  if (identity_ok && !g_identity_digest.stopped()) {
                    phase_start = rs::warm_now_ns();
                    CalibLiveReader reader(copy);
                    const auto ranges = reader.readonly_ranges();
                    times.readonly_range_count = ranges.size();
                    for (auto [lo, hi] : ranges) times.readonly_bytes += hi - lo;
                    times.readable_range_count = reader.readable_range_count();
                    times.reader_ns = rs::warm_now_ns() - phase_start;
                    if (!reader.error().empty()) error = "live reader: " + reader.error();
                    else if (ranges.empty()) error = "no read-only main-image mappings";
                    else {
                      StoppableCalibReader memory(reader, g_identity_digest.stop_flag());
                      derive_live_scan(memory, vptr, table, std::move(identity), &scan);
                    }
                    if (!error.empty()) checks.push_back({"derive_typeinfo", false, error});
                  }
                  scan.checks.insert(scan.checks.begin(), checks.begin(), checks.end());
                  if (!error.empty()) scan.error = error;
                  times.typeinfo_ns = scan.times.typeinfo_ns;
                  times.abstract_ns = scan.times.abstract_ns;
                  times.slots_ns = scan.times.slots_ns;
                  times.anchors_ns = scan.times.anchors_ns;
                }
              }
              result.scan.times = times;
              result.scan_ns = rs::warm_now_ns() - scan_start;
            }
            return result;
          }, [] { g_identity_event.post(); });
          return false;
        } catch (const std::exception &e) {
          g_state.identity_pending = false;
          error = e.what();
          fingerprint_ok = false;
        }
      }
    } else {
      g_state.fingerprint_ns += rs::warm_now_ns() - start;
    }
    if (!fingerprint_ok) g_state.fingerprint_error = error;
  }
  if (!fingerprint_ok) {
    log_line("fingerprint: " + error);
    if (derived) {
      g_state.derive_error = error;
      g_state.checks.push_back({"derive_census", true, "not-run"});
      g_state.checks.push_back({"derive_identity", false, error});
      log_derive_times();
    }
    refuse(derived ? "derive-failed" : "fingerprint-unavailable");
    return true;
  }
  collect_environment_description();

  if (!derived && !check_fingerprint(g_state.calib, g_state.fp, &g_state.checks)) {
    refuse("fingerprint-mismatch");
    return true;
  }
  // Both the recorded and the derived path: an engine without a profile is refused before
  // any layout is read or any slot is called.
  const EngineProfile *profile =
      engine_profile_for_identity(g_state.fp.version_string, g_state.fp.build_id,
                                  g_state.fp.platform);
  if (profile == nullptr) {
    g_state.checks.push_back(
        {"engine_profile", false, "no engine profile for '" + g_state.fp.version_string + "' on " +
                                      g_state.fp.platform});
    refuse(derived ? "derive-failed" : "fingerprint-mismatch");
    return true;
  }
  select_engine_profile(*profile);
  if (g_iface.object_callbacks && separate_render_thread()) {
    refuse("render-thread-separate");
    return true;
  }
  if (const std::string why = rigid3d_refusal(*profile, g_rearm.rigid3d); !why.empty()) {
    g_state.checks.push_back({"engine_profile", false, why});
    refuse(why);
    return true;
  }
  if (const std::string why = canvas2d_refusal(*profile, g_rearm.canvas2d); !why.empty()) {
    g_state.checks.push_back({"engine_profile", false, why});
    refuse(why);
    return true;
  }
  if (!(derived && g_state.fingerprint_async) && singleton_object("RenderingServer") == nullptr) {
    // Startup-loaded extensions reach SCENE initialisation before the engine
    // singletons are registered. Not a failure yet: retry from the startup and
    // frame callbacks.
    log_line("RenderingServer singleton not registered yet; deferring");
    g_state.checks.clear();
    return false;
  }
  if (derived) {
    AbiTable table;
    bool derive_ok = false;
    if (g_state.fingerprint_async) {
      ImageDigestResult result;
      if (!g_identity_digest.result(&result)) return false;
      const auto &scan = result.scan;
      derive_times = scan.times;
      worker_scan_ns = result.scan_ns;
      table = result.derive_table;
      const auto fail = [&](const char *name, const std::string &detail) {
        g_state.checks.push_back({"derive_census", true, "not-run"});
        g_state.checks.push_back({name, false, detail});
        error = detail;
      };
      if (!result.derive_table_ok) {
        fail("derive_abi_table", result.derive_abi_error);
      } else if (!result.derive_singleton_present || !result.derive_vptr) {
        fail("derive_typeinfo", "RenderingServer singleton unavailable");
      } else {
        const auto singleton_start = rs::warm_now_ns();
        void *singleton = singleton_object("RenderingServer");
        uint64_t vptr = 0;
        if (singleton) std::memcpy(&vptr, singleton, sizeof(vptr));
        derive_times.singleton_ns += rs::warm_now_ns() - singleton_start;
        if (!singleton) {
          fail("derive_typeinfo", "RenderingServer singleton unavailable");
        } else if (vptr != result.derive_vptr) {
          fail("derive_vptr", "RenderingServer vptr changed during identity worker scan");
        } else if (!scan.attempted) {
          fail("derive_typeinfo", "identity worker scan unavailable");
        } else {
          g_state.checks.insert(g_state.checks.end(), scan.checks.begin(), scan.checks.end());
          derive_ok = scan.ok;
          error = scan.error;
          if (derive_ok) g_state.calib = scan.calib;
        }
      }
    } else if (!load_abi_table(g_state.abi_table_path, &table, &error)) {
      g_state.checks.push_back({"derive_census", true, "not-run"});
      g_state.checks.push_back({"derive_abi_table", false, error});
    } else {
      derive_ok = derive_live_calibration(table, g_state.fp, &g_state.calib, &g_state.checks,
                                          &error, g_state.fingerprint_async, &derive_times);
    }
    if (!derive_ok) {
      g_state.derive_error = error;
      log_derive_times();
      log_line("derive: " + error);
      refuse("derive-failed");
      return true;
    }
    g_state.derived_record = serialize_derived_calibration(g_state.calib, table);
  }
  // The profile's own slots, the live layout, then the behavioural probe: the first slot call.
  const char *live_refusal = check_live_engine(
      g_state.calib, g_state.fp, &g_state.facts, &g_state.checks, &g_state.shadow,
      derived ? &slot_mask_ns : nullptr, derived ? &behaviour_ns : nullptr);
  log_derive_times();
  if (live_refusal != nullptr) {
    refuse(live_refusal);
    return true;
  }

  // Which hooks the record allows. A required (gate -1) hook the record does
  // not name refuses in both modes, so validate predicts arm; an optional hook
  // it does not name (a record from an older calibrator) is left out and
  // reported, not refused. Pure bookkeeping: nothing is called or written.
  HookPlan &plan = g_state.plan;
  // Plan viewport hooks when enabled and available. Invalid settings keep the default hook
  // plan and refuse the stream at arm.
  if (!rs::parse_viewports_policy(grc::rs::env("GRC_VIEWPORTS"),
                                  GRC_TEST_SWITCH("GRC_VIEWPORT_SABOTAGE"), &g_viewports.policy,
                                  &g_viewports.error)) {
    log_line("viewports: " + g_viewports.error + " (the stream will refuse)");
  }
  hooks_set_viewports(g_viewports.policy.on,
                      g_viewports.policy.sabotage == rs::ViewportSabotage::NoAdjacency);
  hooks_set_canvas2d(g_rearm.canvas2d);
  const bool plan_ok = hooks_plan(g_state.calib, &plan);
  {
    hooks_set_viewports_live();
    g_viewports.live = hooks_viewports_live();
    log_line(std::string("viewports: mode=") + rs2::to_wire(viewports_mode()) +
             " hooked=" + (hooks_viewports_planned() ? "true" : "false") +
             " live=" + (g_viewports.live ? "true" : "false") + " sabotage=" +
             rs::viewport_sabotage_name(g_viewports.policy.sabotage));
  }
  g_state.checks.push_back({"hook_plan", plan_ok, hooks_plan_detail(plan)});
  if (!plan.omitted.empty()) {
    log_line("hooks: " + hooks_plan_detail(plan));
  }
  if (!plan_ok) {
    refuse("slot-mask-mismatch");
    return true;
  }

  g_state.identity_check_count = g_state.checks.size();
  g_state.identity_checked = true;
  }  // process identity and immutable hook plan

  // Resolve the shim and pre-draw pump defaults once the display server is known.
  {
    const char *ct = grc::rs::env("GRC_HEADLESS_CANVAS_TEXTURE");
    const char *pt = grc::rs::env("GRC_HEADLESS_PARTICLES");
    const char *pump = grc::rs::env("GRC_PREDRAW_PUMP");
    const bool on = rs::headless_defaults_apply(g_state.display_server);
    g_state.headless_defaults = on;
    g_state.ct_shim_defaulted = on && (ct == nullptr || std::strcmp(ct, "auto") == 0);
    g_state.ct_shim_env = rs::resolve_headless_default(ct, on, "synthesize", "");
    g_state.ct_shim_env_set = ct != nullptr || on;
    g_state.pt_shim_env = rs::resolve_headless_default(pt, on, "synthesize", "");
    g_state.pump_env = rs::resolve_headless_default(pump, on, "1", "");
    if (on) {
      log_line("headless defaults: GRC_HEADLESS_CANVAS_TEXTURE=" +
               g_state.ct_shim_env + " GRC_HEADLESS_PARTICLES=" + g_state.pt_shim_env +
               " GRC_PREDRAW_PUMP=" + g_state.pump_env);
    }
  }

  // The CanvasTexture shim hands the engine RIDs the server never returned. Only the dummy rasterizer
  // of a `headless` display server ignores, so an opt-in on any other host refuses the whole
  // capture -- typed, before anything is hooked -- rather than arming without it. Decided in both
  // modes, so validate predicts arm.
  if (g_state.ct_shim_env_set) {
    std::string why;
    bool ok = rs::parse_canvas_texture_shim_mode(g_state.ct_shim_env.c_str(),
                                                 &g_state.ct_shim_mode, &why);
    if (!ok) {
      log_line("canvas texture shim: " + why);
      why = "canvas-texture-shim-invalid";
    } else {
      ok = rs::canvas_texture_shim_may_arm(g_state.ct_shim_mode, g_state.display_server, &why);
    }
    g_state.checks.push_back(
        {"canvas_texture_shim", ok,
         "GRC_HEADLESS_CANVAS_TEXTURE=" + g_state.ct_shim_env + " display_server=" +
             g_state.display_server + (ok ? std::string() : " -> " + why)});
    if (!ok) {
      g_state.ct_shim_state = "refused";
      g_state.ct_shim_reason = why;
      rs::canvas_texture_shim().configure(rs::CanvasTextureShimMode::Off, g_state.display_server);
#if SCENEWIRE_DEV_PATHS
      emit_canvas_texture_shim();
#endif
      refuse(why);
      return true;
    }
  }

  if (g_rearm.canvas2d >= 2) {
    std::string why;
    const char *round = rs::env("GRC_SKELETON_ROUND");
    rs::skeleton::Grids grids;
    if (!rs::skeleton::parse(round, &grids)) {
      refuse("invalid GRC_SKELETON_ROUND (expected off or P,T)");
      return true;
    }
    rs::mirror_instance().set_skeleton_grids(grids);
    if (!rs::SkeletonShim::validate(skeleton_mode, g_state.display_server, &why)) {
      refuse(why);
      return true;
    }
  }

  // The particles RID shim and pre-draw pump can arm only on a headless display server.
  {
    std::string why;
    bool ok = rs::parse_particles_shim_mode(g_state.pt_shim_env.c_str(), &g_state.pt_shim_mode,
                                            &why) &&
              rs::parse_predraw_pump(g_state.pump_env.c_str(), &g_state.pump, &why);
    if (!ok) {
      log_line("particles shims: " + why);
      why = "particles-shim-invalid";
    } else {
      ok = rs::particles_shim_may_arm(g_state.pt_shim_mode, g_state.display_server, &why);
      if (ok && g_state.pump && g_state.display_server != "headless") {
        ok = false;
        why = "predraw-pump-not-headless";
      }
    }
    if (!g_state.pt_shim_env.empty() || !g_state.pump_env.empty()) {
      g_state.checks.push_back({"particles_shims", ok,
                                "GRC_HEADLESS_PARTICLES=" + g_state.pt_shim_env +
                                    " GRC_PREDRAW_PUMP=" + g_state.pump_env + " display_server=" +
                                    g_state.display_server + (ok ? std::string() : " -> " + why)});
    }
    if (!ok) {
      rs::particles_shim().configure(rs::ParticlesShimMode::Off);
      refuse(why);
      return true;
    }
    why = hooks_canvas2d_refusal(g_state.display_server == "headless", g_state.pump);
    if (!why.empty()) {
      refuse(why);
      return true;
    }
  }

  // HTR (rs_texture_release.h): GRC_HEADLESS_TEXTURE_RELEASE. Unlike the shims above, `on` on a
  // rendered host is ignored, typed and logged, not refused: off is always safe there. Only an
  // invalid value (or fault knob) refuses the capture. Decided in both modes, so validate predicts
  // arm.
  {
    const char *htr = grc::rs::env("GRC_HEADLESS_TEXTURE_RELEASE");
    const char *fault = GRC_TEST_SWITCH("GRC_HEADLESS_TEXTURE_RELEASE_FAULT");
    g_state.htr_env_set = htr != nullptr;
    g_state.htr_env = htr != nullptr ? htr : "";
    std::string why;
    const bool ok = rs::parse_texture_release(htr, &g_state.htr_mode, &why) &&
                    rs::parse_texture_release_fault(fault, &g_state.htr_fault, &why);
    if (!ok) {
      log_line("headless texture release: " + why);
      g_state.htr_env_set = true;  // reported, so the refusal is visible in result.json
      g_state.htr_state = "refused";
      g_state.htr_reason = "headless-texture-release-invalid";
      g_state.checks.push_back({"headless_texture_release", false,
                                "GRC_HEADLESS_TEXTURE_RELEASE=" + g_state.htr_env + " -> " +
                                    g_state.htr_reason});
#if SCENEWIRE_DEV_PATHS
      emit_headless_texture_release();
#endif
      refuse(g_state.htr_reason);
      return true;
    }
    const rs::TextureReleaseDecision d =
        rs::resolve_texture_release(g_state.htr_mode, g_state.display_server);
    g_state.htr_state = d.state;
    g_state.htr_reason = d.reason;
    if (g_state.htr_env_set) {
      g_state.checks.push_back({"headless_texture_release", true,
                                "GRC_HEADLESS_TEXTURE_RELEASE=" + g_state.htr_env +
                                    " display_server=" + g_state.display_server + " -> " +
                                    g_state.htr_state});
      log_line("headless texture release: " + g_state.htr_state +
               (g_state.htr_reason.empty()
                    ? std::string()
                    : " (" + g_state.htr_reason + ", display_server=" + g_state.display_server +
                          ")") +
               (g_state.htr_fault != rs::TextureReleaseFault::None
                    ? std::string(" fault=") + rs::texture_release_fault_name(g_state.htr_fault)
                    : std::string()));
    }
  }

#if SCENEWIRE_DEV_PATHS
  g_api_fault = env_string("GRC_API_FAULT");
  if (!g_api_fault.empty() && g_api_fault != "api-early-armed" &&
      g_api_fault != "disarm-joins-on-main") {
    refuse("api-fault-invalid");
    return true;
  }
#endif
  // LS1: GRC_STANDBY_FAULT, parsed in every mode so validate predicts arm and standby.
  {
    std::string why;
    if (!rs::parse_standby_fault(GRC_TEST_SWITCH("GRC_STANDBY_FAULT"), &g_state.standby_fault, &why)) {
      log_line("standby: " + why);
      refuse("standby-fault-invalid");
      return true;
    }
  }

  if (g_state.mode != "arm" && g_state.mode != "standby" && g_state.mode != "detached") {
    decide("validated", std::string());
    return true;
  }
  }  // !g_state.hooks_patched: the checks run once

  // One-time setup, run with the vptr store only: with GRC_ARM_DEFER_FRAMES the attempt returns
  // false each deferred frame and is re-called, and none of this is idempotent -- the shims'
  // configure() resets their RID tables (two CanvasTextures made in different deferred frames
  // would share a private RID) and a second predraw_pump_connect fails (the engine then logs an
  // error every frame).
  if (!g_state.hooks_patched) {
    hooks_init_image_binds();
    // HTR: the placeholder is made here, on the main thread before the vptr store (not at the
    // stream start: a create the hooks see before the arm must already find it under the fault
    // knob), and the hook's flags are set once.
    if (g_state.htr_state == "active") {
      std::string why;
      if (!hooks_release_placeholder_create(&why)) {
        log_line("headless texture release: " + why + " -> ignored");
        g_state.htr_state = "ignored";
        g_state.htr_reason = "placeholder-unavailable";
      }
    }
    rs::texture_release_configure(
        (g_state.htr_state == "active" ? rs::kReleaseActive : 0u) |
#if SCENEWIRE_DEV_PATHS
        (g_state.htr_env_set ? rs::kReleaseTimed : 0u) |
#endif
        (g_state.htr_state == "active" &&
                 g_state.htr_fault == rs::TextureReleaseFault::IgnorePredicate
             ? rs::kReleaseFaultIgnorePredicate
             : 0u));
#if SCENEWIRE_DEV_PATHS
    emit_headless_texture_release();
#endif
    // PM5: configured before the vptr store, so the first hooked particles_create already sees it.
    rs::skeleton_shim().configure(skeleton_mode == "synthesize");
    rs::particles_shim().configure(g_state.pt_shim_mode);
    if (g_state.pt_shim_mode == rs::ParticlesShimMode::Synthesize) {
      log_line("particles shim: synthesize armed (display server " + g_state.display_server + ")");
    }
    // PM5's predraw pump is connected at each arm (arm_prepare), LS3.
    if (!hooks_image_details_available()) {
      log_line("Image method binds unavailable: texture captures will omit details");
    }
    // Configured before the vptr store, so the first hooked canvas_texture_create already sees it.
    rs::canvas_texture_shim().configure(g_state.ct_shim_mode, g_state.display_server);
    if (g_state.ct_shim_mode == rs::CanvasTextureShimMode::Synthesize) {
      g_state.ct_shim_state = "armed";
      log_line("canvas texture shim: synthesize armed (display server " + g_state.display_server +
               ")");
    }
    // the registry records from the vptr store on, so it
    // is configured here from GRC_ADOPT (and its two GRC_ADOPT_FAULT knobs), before the first
    // hooked create. The stream setup parses and validates both again at the arm; an invalid
    // value refuses the stream there, so here it only leaves the registry off.
    {
      const char *adopt_env = grc::rs::env("GRC_ADOPT");
      // GRC_MODE=standby implies GRC_ADOPT=arm (an arm from standby
      // adopts what the registry recorded); an explicit value is taken as given.
      const bool adopt = adopt_env != nullptr ? std::string(adopt_env) == "arm"
                                              : (g_state.mode == "standby" || g_state.mode == "detached");
      rs::AdoptFault fault = rs::AdoptFault::None;
      std::string fault_error;
      rs::RegistryFault registry_fault = rs::RegistryFault::None;
      if (rs::parse_adopt_fault(GRC_TEST_SWITCH("GRC_ADOPT_FAULT"), adopt, &fault, &fault_error)) {
        if (fault == rs::AdoptFault::RegistryOff) {
          registry_fault = rs::RegistryFault::Off;
        } else if (fault == rs::AdoptFault::RegistryKeepFreed) {
          registry_fault = rs::RegistryFault::KeepFreed;
        } else if (fault == rs::AdoptFault::RegistrySkipParams) {
          registry_fault = rs::RegistryFault::SkipParams;  // LAR3
        } else if (fault == rs::AdoptFault::RegistryDropBinding) {
          registry_fault = rs::RegistryFault::DropBinding;  // LAR4
        } else if (fault == rs::AdoptFault::RegistrySkipParticles) {
          registry_fault = rs::RegistryFault::SkipParticles;  // LAR5
        }
      }
      rs::registry_configure(adopt, registry_fault, rs::kRegistryDefaultCap, g_state.preserve_lean);
      // VS2: the viewport family is recorded (standby included) only when viewports are live.
      rs::registry_set_viewports(g_viewports.live);
      if (adopt) {
        g_state.hold_configured = true;
        g_state.hold_state = "ignored";
        if (!rs::registry_on()) {
          g_state.hold_reason = "registry-off";
        } else if (g_state.display_server != "headless") {
          g_state.hold_reason = "not-headless";
        } else {
          g_state.hold_state = "active";
          g_state.hold_reason.clear();
        }
        g_state.hold_fault =
            fault == rs::AdoptFault::HoldOff || fault == rs::AdoptFault::HoldOffSkipRepublish
                ? rs::adopt_fault_name(fault)
                : "none";
        rs::hold_set_active(g_state.hold_state == "active");
        log_line("hold: " + g_state.hold_state +
                 (g_state.hold_reason.empty() ? std::string() : " (" + g_state.hold_reason + ")"));
      }
      if (adopt) {
        log_line(std::string("registry: ") + (rs::registry_on() ? "recording" : "off") +
                 " (fault " + rs::registry_fault_name(registry_fault) + ")");
      }
    }
    if (g_state.htr_mode == rs::TextureReleaseMode::Always) {
      g_state.evict_state = "ignored";
      if (g_state.htr_state != "active") {
        g_state.evict_reason = g_state.htr_reason;
      } else if (!rs::registry_on()) {
        g_state.evict_reason = "registry-off";
      } else {
        g_state.evict_state = "active";
        g_state.evict_reason.clear();
      }
#if SCENEWIRE_DEV_PATHS
      const bool rss_test = env_string("GRC_TEST_EVICT_RSS") == "1";
#else
      constexpr bool rss_test = false;
#endif
      rs::evict_configure(g_state.evict_state == "active", rss_test,
                          g_state.evict_state, g_state.evict_reason);
      log_line("evict: " + g_state.evict_state +
               (g_state.evict_reason.empty() ? std::string() : " (" + g_state.evict_reason + ")"));
    }
    // both tables are built once, here; the standby table is
    // published first, whatever the mode, and an arm is one more store to the armed table.
    // GRC_STANDBY_FAULT edits only the standby table's membership.
    for (size_t i = 0; i < g_state.plan.replacements.size(); ++i) {
      g_state.plan.replacements[i].standby =
          rs::standby_hook_under(g_state.plan.planned[i], g_state.standby_fault, g_rearm.canvas2d);
    }
    std::string arm_error;
    const bool built = g_state.shadow.built() ||
        g_state.shadow.build(g_state.facts.singleton, static_cast<size_t>(g_state.calib.slot_count),
                             g_state.plan.replacements, &arm_error);
    if (built && !g_state.shadow.publish(ShadowVtable::Table::Standby)) {
      arm_error = "the singleton's vptr is not the engine's";
    }
    if (!built || g_state.shadow.published() != ShadowVtable::Table::Standby) {
      log_line("arm: " + arm_error);
      if (g_state.ct_shim_state == "armed") {
        rs::canvas_texture_shim().configure(rs::CanvasTextureShimMode::Off, g_state.display_server);
        g_state.ct_shim_state = "refused";
        g_state.ct_shim_reason = "arm-failed";
      }
      rs::particles_shim().configure(rs::ParticlesShimMode::Off);
      rs::registry_configure(false, rs::RegistryFault::None);
      rs::hold_set_active(false);
      if (g_state.hold_configured) {
        g_state.hold_state = "ignored";
        g_state.hold_reason = "arm-failed";
      }
      if (g_state.htr_mode == rs::TextureReleaseMode::Always) {
        g_state.evict_state = "ignored";
        g_state.evict_reason = "arm-failed";
        rs::evict_configure(false, false, g_state.evict_state, g_state.evict_reason);
      }
      if (g_state.pump_connected) {
        rs::predraw_pump_disconnect();
        g_state.pump_connected = false;
      }
      refuse("arm-failed");
      return true;
    }
    g_state.hooks_patched = true;
    g_state.vptr_written = true;
    log_line("vtable: standby table published (" + std::to_string(g_state.shadow.standby_slots()) +
             " of " + std::to_string(g_state.shadow.armed_slots()) + " planned slots" +
             (g_state.standby_fault != rs::StandbyFault::None
                  ? std::string(", fault ") + rs::standby_fault_name(g_state.standby_fault)
                  : std::string()) +
             ")");
    // canvas2d: here the global shader hooks have just gone in, and at scene init nothing ran since
    // the load, so the statement is what the table starts from.
    if (g_rearm.project_globals) {
      rs::project_globals_state(std::strcmp(phase, "scene-init") == 0);
    }
  }
  if (g_state.mode != "detached" && !g_state.preserve_lean) {
    [[maybe_unused]] const bool attached = rs::canvas_texture_resolver_attach(g_state.calib, g_state.fp);
#if SCENEWIRE_DEV_PATHS
    // Only the call that attaches writes evidence, even when a deferred arm retries.
    if (attached) emit("canvas-texture-resolver.json", rs::canvas_texture_resolver_json());
#endif
  }
  if (g_state.mode == "standby" || g_state.mode == "detached") {
    // LS1: loaded, the standby table published, nothing streaming; LS2's arm() leaves this state.
    g_state.standby = true;
    decide("standby", std::string());
    if (g_state.mode == "detached") {
      // Pending identity already exposed Detached to callers. With no queued attach,
      // release the initial standby publication even though detach() is idempotent.
      if (g_api->attachment() == cap::Attachment::Detached) attachment_detach();
      else g_api->detach({}, attachment_detach);
    } else if (env_positive("GRC_ADOPT_FRAME_BUDGET_US", 4000, &g_stream.adopt_frame_budget_us))
      rs::adopt_census_attach(g_state.display_server == "headless");
    return true;
  }
  // LATE-SPINE: the vtable is patched (the hooks observe resource creation) but the arm itself
  // (adoption/snapshot/publish) is deferred; the frame callback retries and completes it once the
  // defer frame passes.
  if (g_state.defer_arm_frames != 0 && g_state.frames_total < g_state.defer_arm_frames) {
    if (g_api) g_api->loaded(cap::State::Arming);
    if (!g_state.defer_logged) {
      g_state.defer_logged = true;
      log_line("arm deferred until frame " + std::to_string(g_state.defer_arm_frames) +
               " (hooks patched, retries are silent)");
    }
    return false;
  }
  arm_now(phase);
  return true;
}

}  // namespace entry_impl

namespace {

// LS0: a capture that patched the vtable and never armed (a deferred arm that never came, a
// standby seat) restores it at shutdown and at deinitialize too. do_disarm returns early when not
// armed, so before this the hooks outlived the library's teardown; on a signal-driven exit that
// turned SIGABRT into SIGSEGV.
void restore_unarmed(const char *phase) {
  // LS3: a disarm that published the standby table is restored here too (standby_restore).
  if (g_state.armed || !g_state.vptr_written ||
      g_state.shadow.published() == ShadowVtable::Table::Engine ||
      (!g_state.disarmed && !g_state.unarmed_restore_phase.empty())) {
    return;
  }
  bool was_shadow = false;
  bool restored = false;
  g_state.shadow.disarm(&was_shadow, &restored);
  if (g_state.pump_connected) {
    rs::predraw_pump_disconnect();
    g_state.pump_connected = false;
  }
  if (g_state.disarmed) {
    g_state.standby_restore_phase = phase;
    log_line(std::string("standby restore from ") + phase + " restored=" +
             (restored ? "true" : "false"));
    return;
  }
  g_state.unarmed_restore_phase = phase;
  g_state.unarmed_restore_restored = restored;
  log_line(std::string("unarmed restore from ") + phase + " was_shadow=" +
           (was_shadow ? "true" : "false") + " restored=" + (restored ? "true" : "false"));
}

}  // namespace

namespace entry_impl {

bool disarm_hooks(const char *phase) {
  g_stream.static_textures.clear();
  g_stream.once_hold.clear();
  rs::mirror_instance().once_inputs({}, false);
  g_presentation.pending.reset();
  grc::audio::cue_credential_clear();  // the arm's track credential ends with it
  if (!g_state.armed) {
    restore_unarmed(phase);
    return false;
  }
  bool was_shadow = false;
  bool restored = false;
  // LS3 (Q3): a disarm while the registry records publishes the standby table, so the registry
  // stays fed for the next arm; shutdown and unload, and a capture without the registry (nothing
  // a re-arm could adopt), restore the engine's.
  const std::string p = phase;
  if (rs::registry_on() && p != "shutdown" && p != "deinitialize" &&
      g_state.shadow.publish(ShadowVtable::Table::Standby)) {
    was_shadow = true;
    g_state.disarm_table = "standby";
  } else {
    g_state.shadow.disarm(&was_shadow, &restored);
    g_state.disarm_table = restored ? "engine" : "none";
  }
  g_state.armed = false;
  if (g_state.pump_connected) {
    rs::predraw_pump_disconnect();  // PM5
    g_state.pump_connected = false;
  }
  g_state.disarmed = true;
  g_state.disarm_was_shadow = was_shadow;
  g_state.disarm_restored = restored;
  g_state.disarm_frame = static_cast<int64_t>(g_state.frames_total);
  log_line(std::string("disarmed from ") + phase + " callback at frame " +
           std::to_string(g_state.frames_total) + " was_shadow=" + (was_shadow ? "true" : "false") +
           " restored=" + (restored ? "true" : "false"));
  return true;
}

void disarm_evidence() {
  if (rs::shader_clock().draw_hooked) {
    // P3-CK: what the hooked clock summed (render-stream.md "Transaction record").
    const rs::ShaderClock &clock = rs::shader_clock();
    char total[64];
    std::snprintf(total, sizeof(total), "%.17g", clock.total);
    log_line(std::string("shader-clock: source=") + rs::shader_clock_source() +
             " draws=" + std::to_string(clock.draws) + " ticks=" + std::to_string(clock.ticks) +
             " advanced=" + std::to_string(clock.advanced) + " total=" + total +
             " origin=" + rs::shader_clock_origin() +
             " first_tick_process_frames=" + std::to_string(clock.start_process_frames) +
             " first_tick_frames_drawn=" + std::to_string(clock.start_drawn) +
             " draws_missed=" + std::to_string(rs::shader_clock_draws_missed()));
  }
#if SCENEWIRE_DEV_PATHS
  emit("disarm.json", disarm_json());
  emit_load("counters.json", hooks_counters_json(g_state.frames_total, g_state.frames_armed));
  emit_registry();
  if (rs::texture_cache().enabled()) {
    emit("texture-cache.json", hooks_texture_cache_json());  // G8kc
    // A later shutdown still writes result.json after disarm has released the cache.
    g_stream.final_texture_cache_stats = rs::texture_cache().stats();
  }
  emit_canvas_texture_shim();
  emit_headless_texture_release();
  perf_finish();
  emit_load("result.json", result_json());
#endif
}

}  // namespace entry_impl

namespace {

// Q3's root min_size: put back what was there before the arm, if what the arm wrote is still set.
void rearm_restore_min_size() {
  if (!g_rearm.min_written) return;
  void *window = !g_root_finalized && g_rearm.window_id != 0 &&
                         g_iface.object_get_instance_from_id != nullptr
                     ? g_iface.object_get_instance_from_id(g_rearm.window_id) : nullptr;
  if (window == nullptr) {
    g_rearm.min_restore = "root-gone";
    return;
  }
  if (rearm_fault("skip-root-restore")) {
    g_rearm.min_restore = "skipped";
    return;
  }
  int32_t now[2] = {0, 0};
  if (!g_rearm.min_recorded || !rs::root_get_min_size(window, now)) {
    g_rearm.min_restore = "unreadable";
  } else if (now[0] != g_rearm.min_set[0] || now[1] != g_rearm.min_set[1]) {
    g_rearm.min_restore = "changed";  // somebody else set it since: theirs stays
  } else {
    g_rearm.min_restore = rs::root_write_min_size(window, g_rearm.min_before[0],
                                                  g_rearm.min_before[1])
                              ? "restored"
                              : "unreadable";
  }
}

}  // namespace

namespace entry_impl {

bool inflight_ready(bool blocking) {
  if (rearm_fault("skip-inflight-wait")) return true;
  auto &t = g_api_teardown;
  for (;;) {
    // Pairs prior seq_cst arm-flag clears with OffmainGuard's increment and flag reads.
    const int count = hooks_offmain_inflight();
    t.inflight_max = std::max(t.inflight_max, count);
    if (count == 0) return true;
    if (t.inflight_wait_start_ns == 0) t.inflight_wait_start_ns = monotonic_ns();
    if (!t.inflight_wait_timeout && monotonic_ns() - t.inflight_wait_start_ns > 5000000000ULL) {
      t.inflight_wait_timeout = true;
      log_line("teardown: off-main in-flight wait exceeded 5 s; release still waits");
    }
    if (!blocking) { ++t.inflight_wait_frames; return false; }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

// LS3 (Q3 "Reset at disarm"): after the end records, the linger and every join, frees what the
// arm built, so the capture holds what one that never armed would. Main thread.
void arm_release() {
  auto test_reader_release = hooks_test_arm_release();
  const uint64_t t0 = monotonic_ns();
  // Live: every carrier has stopped and the hub has finished (live_close_finish, which detached
  // the track receivers) by now.
  g_live.tracks.reset();
  if (rearm_fault("keep-hub") && g_live.hub != nullptr) {
    g_rearm.kept_hubs.push_back(std::move(g_live.hub));
  }
  g_live.hub.reset();  // joins the Former thread
  g_live.ws = nullptr;
  if (rearm_fault("keep-listener") && g_live.carriers != nullptr) {
    g_rearm.kept_carriers.push_back(std::move(g_live.carriers));
    if (g_live.tls != nullptr) g_rearm.kept_tls.push_back(std::move(g_live.tls));
  }
  g_live.carriers.reset();  // closes the listen sockets and wake pipes; destroys v1 carriers
  g_live.tls.reset();
  scrub_tls_pem();
  if (rearm_fault("keep-served") && g_live.served != nullptr) {
    g_rearm.kept_served.push_back(std::move(g_live.served));
  }
  g_live.audio_resources.reset();
  g_live.served.reset();
  live::carrier_registry().reopen();
  // The stream: the sinks' end already joined the writer.
  g_stream.publisher.reset();
  g_stream.full_sink.reset();
  g_stream.patch_sink.reset();
  g_stream.store.reset();
  g_stream.writer.reset();
  g_stream.holdback = rs::HoldBack();
  [[maybe_unused]] const auto htr_restore = rs::adopt_htr_restore(g_stream.adopt_fault, g_root_finalized);
  // Every off-main mirror write still in flight lands before the mirror goes.
  if (!rearm_fault("skip-mirror-reset")) {
    rs::mirror_release();
  }
  if (g_state.htr_mode == rs::TextureReleaseMode::Always) rs::evict_queue().unpark_all();
  const std::size_t log_freed = rs::resource_log().release();
  const std::size_t mesh_freed = hooks_release_arm();
  rs::adopt_set_viewports_live(false);  // VS2: whatever path ended the arm (refused, failed, disarm)
  const std::size_t adopt_freed = rs::adopt_release();
  g_meta.host.release();
  g_meta.on = false;
  recipes_close();
  rs::texture_cache().close();
  rs::settings_install({});
  // Detach also cleans a standby attachment at shutdown. Its last arm was already released;
  // keep that arm's restoration result and evidence instead of writing it into the load path.
  if (g_rearm.release_recorded) return;
  g_rearm.release_recorded = true;
  rearm_restore_min_size();
  rs::collect_private_heap();  // the main thread made most of what a stream held
  if (g_rearm.trim) {
    rs::heap_trim();  // GRC_TEST_TRIM_AT_DISARM (test only): RSS then reads what is held
  }
#if SCENEWIRE_DEV_PATHS
  JsonWriter json;
  json.object_begin();
  json.field("schema", std::string("render-stream-teardown/1"));
  json.field("arm_index", static_cast<int64_t>(g_rearm.arm_index));
  json.field("frame", static_cast<int64_t>(g_state.frames_total));
  json.field("fault", g_rearm.fault);
  json.field("root_finalized", g_root_finalized);
  json.field("inflight_wait_frames", static_cast<int64_t>(g_api_teardown.inflight_wait_frames));
  json.field("inflight_max", static_cast<int64_t>(g_api_teardown.inflight_max));
  json.field("inflight_wait_timeout", g_api_teardown.inflight_wait_timeout);
  if (env_string("GRC_TEST_INFLIGHT_SITE") == "admission") {
    json.field("uncounted_arm_accesses", static_cast<int64_t>(hooks_test_uncounted_accesses()));
    json.field("held_free_registered", hooks_test_freed_registered());
  }
  json.field("release_us", static_cast<int64_t>((monotonic_ns() - t0) / 1000));
  json.key("freed").object_begin();
  json.field("resource_log", static_cast<int64_t>(log_freed));
  json.field("mesh_buffers", static_cast<int64_t>(mesh_freed));
  json.field("adopt", static_cast<int64_t>(adopt_freed));
  json.object_end();
  json.key("root_min_size").object_begin();
  json.field("written", g_rearm.min_written);
  json.key("before").array_begin();
  json.integer(g_rearm.min_before[0]);
  json.integer(g_rearm.min_before[1]);
  json.array_end();
  json.key("set").array_begin();
  json.integer(g_rearm.min_set[0]);
  json.integer(g_rearm.min_set[1]);
  json.array_end();
  json.field("restore", g_rearm.min_restore);
  json.object_end();
  json.key("htr_restore").object_begin();
  json.field("candidates", static_cast<int64_t>(htr_restore.candidates));
  json.field("restored", static_cast<int64_t>(htr_restore.restored));
  json.field("unavailable", static_cast<int64_t>(htr_restore.unavailable));
  json.field("mismatch", static_cast<int64_t>(htr_restore.mismatch));
  json.field("not_placeholder", static_cast<int64_t>(htr_restore.not_placeholder));
  json.field("skipped_fault", static_cast<int64_t>(htr_restore.skipped_fault));
  json.field("skipped_shutdown", static_cast<int64_t>(htr_restore.skipped_shutdown));
  json.field_or_null("skipped", htr_restore.skipped);
  json.object_end();
  accounting_fields(&json);
  json.object_end();
  emit("teardown.json", json.take());
#endif
  log_line("teardown: arm " + std::to_string(g_rearm.arm_index) + " released in " +
           std::to_string((monotonic_ns() - t0) / 1000) + " us (resource log " +
           std::to_string(log_freed) + ", mesh buffers " + std::to_string(mesh_freed) +
           ", adoption " + std::to_string(adopt_freed) + "; root min_size " +
           g_rearm.min_restore + ")");
}

// P0 runs at the frame boundary: the armed table goes first, then the steps above.
void api_disarm_point(const char *phase) {
  g_api->disarm_point();
  ApiTeardown &t = g_api_teardown;
  t.active = true;
#if SCENEWIRE_DEV_PATHS
  t.first_frame = g_state.frames_total;
  t.last_frame = 0;
  t.callbacks = 0;
  t.max_callback_us = 0;
  t.top.clear();
#endif
  t.evidence_done = false;
  t.inflight_wait_start_ns = 0;
  t.inflight_wait_frames = 0;
  t.inflight_max = hooks_offmain_inflight();
  t.inflight_wait_timeout = false;
#if SCENEWIRE_DEV_PATHS
  t.callback_phase = "disarm";
#endif
  g_live.close_async = true;
  g_live.linger_ns = uint64_t(g_api->pending_disarm().linger_ms) * 1000000;
  disarm_hooks(phase);
  t.step = TeardownStep::Workers;
  api_teardown_advance(false);
}

}  // namespace entry_impl

namespace {

// Validate only the per-arm values here. The existing stream parsers still own policy.
bool api_validate(const rs::Settings &settings, std::string *detail) {
  // Api::arm has already validated the only permitted values for these options.
  // Version 4 takes every shader policy.
  const bool shader_option = g_rearm.rigid3d == 4 || settings.contains("GRC_SHADER_POLICY");
  if (g_rearm.rigid3d && (!shader_option || !settings.contains("GRC_CAPTURE_FRAMES") ||
                         !g_rearm.stream_out.empty() || !g_rearm.patch_out.empty())) {
    *detail = g_rearm.rigid3d == 4
        ? "rigid3d requires GRC_CAPTURE_FRAMES=1 and no file sink"
        : "rigid3d requires GRC_SHADER_POLICY=parametersOnly, GRC_CAPTURE_FRAMES=1 and no file sink";
    return false;
  }
  for (const auto &[key, value] : settings) {
    bool ok = true;
    if (key == "GRC_ROOT_SIZE") {
      RootSizePolicy policy; int32_t wh[2]{};
      ok = parse_root_size_policy(value.c_str(), &policy, wh);
    } else if (key == "GRC_SHADER_POLICY") {
      continue;  // Api::arm already checked the sole permitted override.
    } else if (key == "GRC_TEXTURE_DELIVERY") {
      rs::DeliveryPolicy policy;
      ok = rs::parse_delivery_policy(value.c_str(), &policy, detail);
    } else if (key == "GRC_TEXTURE_PENDING") {
      ok = value.empty() || value == "hold" || value == "publish";
    } else if (key == "GRC_LIVE_CODING") {
      rs::live_coding::Coding coding;
      ok = rs::live_coding::parse_env(value.c_str(), &coding, detail);
    } else if (!value.empty()) {
      ok = value.size() <= 15 && std::all_of(value.begin(), value.end(),
                                            [](char c) { return c >= '0' && c <= '9'; });
      if (ok) {
        const auto n = std::strtoull(value.c_str(), nullptr, 10);
        ok = n > 0 && (key != "GRC_LIVE_MAX_CONNECTIONS" || n <= kLiveMaxConnections);
      }
    }
    if (!ok) {
      if (key == "GRC_LIVE_MAX_CONNECTIONS") {
        *detail = invalid_live_max_connections();
        log_line("arm: refused (" + *detail + ")");
      } else {
        *detail = "invalid " + key;
      }
      return false;
    }
  }
  return true;
}

cap::Value::Object api_state() {
  if (std::this_thread::get_id() != g_api_main) return g_api->state();
  if (std::this_thread::get_id() != g_api_main) return g_api->state();
  const auto stats = rs::registry_stats();
  cap::Value::Object registry;
  // VS2: the viewport family only when viewports are live (registry_reported_families).
  const std::size_t families = rs::registry_reported_families();
  for (std::size_t i = 0; i < families; ++i) {
    registry[rs::registry_family_name(static_cast<rs::RegistryFamily>(i))] =
        cap::Value::Object{{"entries", std::int64_t(stats.family[i].entries)}};
  }
  auto snapshot = g_api->state(g_state.frames_total, std::move(registry));
  snapshot["fingerprint_hash_count"] = std::int64_t(g_state.fingerprint_hash_count);
  snapshot["fingerprint_ns"] = std::int64_t(g_state.fingerprint_ns);
  snapshot["fingerprint_async"] = g_state.fingerprint_async;
  snapshot["identity_ready_ms"] = g_state.identity_ready_ms;
  snapshot["identity_wait_frames"] = std::int64_t(g_state.identity_wait_frames);
  snapshot["requests_queued_on_identity"] = std::int64_t(g_state.requests_queued_on_identity);
  snapshot["frame_callback_registered"] = g_frame_registered;
  const auto table = g_state.shadow.published();
  snapshot["table"] = table == ShadowVtable::Table::Lean ? "lean" :
      table == ShadowVtable::Table::Standby ? "standby" :
      table == ShadowVtable::Table::Armed ? "armed" : "engine";
  cap::Value::Object methods;
  for (const auto &[name, count] : hooks_method_counts()) methods[name] = std::int64_t(count);
  snapshot["hook_methods"] = std::move(methods);
  snapshot["engine_table"] = g_state.shadow.published() == ShadowVtable::Table::Engine;
  snapshot["hook_calls"] = std::int64_t(hooks_total_calls());
  snapshot["hook_entries"] = std::int64_t(hooks_entries());
  snapshot["frame_callbacks"] = std::int64_t(g_state.frames_total);
  snapshot["texture_workers_running"] = rs::texture_worker_pool().running();
  snapshot["hub_active"] = g_live.hub != nullptr;
  snapshot["listener_active"] = g_live.carriers != nullptr;
  const auto adoption = rs::adopt_material_stats();
  snapshot["materials_refused"] = std::int64_t(adoption.materials_refused);
  snapshot["shaders_refused"] = std::int64_t(adoption.shaders_refused);
  const auto threads = rs::thread_census();
  if (threads && threads->named) {
    std::int64_t own = 0;
    for (const auto &[name, count] : *threads->named) own += count;
    snapshot["capture_threads"] = own;
  }
  if (g_live.hub) snapshot["client_tweens"] = g_live.hub->tweens().state();
  if (g_live.hub)
    snapshot["client_flipbooks"] = g_live.hub->flipbooks().state();
  if (g_live.hub) {
    const auto &p = g_live.hub->preview_counters();
    cap::Value::Array times;
    for (auto us : p.compute_us) times.emplace_back(static_cast<std::int64_t>(us));
    snapshot["loading_previews"] = cap::Value::Object{
      {"computed", static_cast<std::int64_t>(p.computed)},
      {"cache_hits", static_cast<std::int64_t>(p.cache_hits)},
      {"records_sent", static_cast<std::int64_t>(p.records_sent)},
      {"bytes_sent", static_cast<std::int64_t>(p.bytes_sent)},
      {"stale_dropped", static_cast<std::int64_t>(p.stale_dropped)},
      {"compute_us", std::move(times)}};
  }
  return snapshot;
}

#if SCENEWIRE_DEV_PATHS
void api_json_value(JsonWriter &j, const cap::Value &v) {
  if (auto p = std::get_if<std::string>(&v.data)) j.string(*p);
  else if (auto p = std::get_if<std::int64_t>(&v.data)) j.integer(*p);
  else if (auto p = std::get_if<bool>(&v.data)) j.boolean(*p);
  else if (auto p = std::get_if<double>(&v.data)) j.float32(static_cast<float>(*p));
  else if (auto p = std::get_if<cap::Value::Object>(&v.data)) {
    j.object_begin();
    for (const auto &[key, value] : *p) { j.key(key); api_json_value(j, value); }
    j.object_end();
  } else if (auto p = std::get_if<cap::Value::Array>(&v.data)) {
    j.array_begin(); for (const auto &value : *p) api_json_value(j, value); j.array_end();
  } else j.null();
}
#endif

}  // namespace

namespace entry_impl {

#if SCENEWIRE_DEV_PATHS
void api_evidence() {
  if (!g_api || !g_api->called()) return;
  JsonWriter j;
  auto snapshot = api_state();
  snapshot["arm_frame"] = std::int64_t(g_api_arm.frame);
  snapshot["published"] = std::int64_t(g_api_arm.published);
  snapshot["texture_workers_running"] = rs::texture_worker_pool().running();
  snapshot["track_inject_prepared"] = !g_live.track_config.inject_mode.empty();
  snapshot["track_inject_pending"] = live::gd_tracks_builtin_pending();
  snapshot["max_callback_us"] = std::int64_t(g_api_teardown.max_callback_us);
  snapshot["callbacks"] = std::int64_t(g_api_teardown.callbacks);
  snapshot["pool_join"] = cap::teardown_join_info(g_api_teardown.pool,
      g_api_teardown.pool_pending, g_api_teardown.encoders_pending);
  snapshot["carrier_join"] = cap::teardown_join_info(g_api_teardown.carriers,
      g_api_teardown.carrier_pending);
  snapshot["sinks_join"] = cap::teardown_join_info(g_api_teardown.sinks,
      g_api_teardown.sinks_pending);
  cap::Value::Array top;
  for (const auto &c : g_api_teardown.top) top.emplace_back(cap::Value::Object{
      {"frame", std::int64_t(c.frame)}, {"us", std::int64_t(c.us)}, {"phase", c.phase}});
  snapshot["top_callbacks"] = std::move(top);
  api_json_value(j, snapshot);
  emit_load("capture-api.json", j.take());
}
#endif

}  // namespace entry_impl

namespace {

bool attachment_attach() {
  if (g_iface.object_callbacks && !root_exit_connected) {
    log_line("attach: frame-callback-unavailable");
    return false;
  }
  if (!check_stream_version()) return false;
  // The immutable tables belong to this process's RenderingServer, never a fresh singleton.
  if (g_state.shadow.built() &&
      (singleton_object("RenderingServer") != g_state.facts.singleton ||
       g_state.shadow.published() != ShadowVtable::Table::Lean)) return false;
  State fresh;
  fresh.shadow = g_state.shadow;
  fresh.identity_checked = g_state.identity_checked;
  fresh.fingerprint_hash_count = g_state.fingerprint_hash_count;
  fresh.fingerprint_ns = g_state.fingerprint_ns;
  fresh.fingerprint_async = g_state.fingerprint_async;
  fresh.fingerprint_error = g_state.fingerprint_error;
  fresh.identity_ready_ms = g_state.identity_ready_ms;
  fresh.identity_wait_frames = g_state.identity_wait_frames;
  fresh.identity_start_frame = g_state.identity_start_frame;
  fresh.requests_queued_on_identity = g_state.requests_queued_on_identity;
  fresh.fp = g_state.fp;
  fresh.calib = g_state.calib;
  fresh.facts = g_state.facts;
  fresh.plan = g_state.plan;
  fresh.identity_check_count = g_state.identity_check_count;
  fresh.checks.assign(g_state.checks.begin(),
                     g_state.checks.begin() + g_state.identity_check_count);
  fresh.derived_record = g_state.derived_record;
  fresh.display_server = g_state.display_server;
  fresh.rendering_driver = g_state.rendering_driver;
  fresh.rendering_method = g_state.rendering_method;
  fresh.calibration_path = g_state.calibration_path;
  fresh.abi_table_path = g_state.abi_table_path;
  fresh.calibration_source = g_state.calibration_source;
  fresh.evidence_dir = g_rearm.evidence_root;
  fresh.evidence_ready = g_state.evidence_ready;
#if SCENEWIRE_DEV_PATHS
  fresh.validation_log_error = g_state.validation_log_error;
#endif
  fresh.mode = "standby";
  fresh.preserve_lean = true;
  fresh.disarm_after_frames = g_state.disarm_after_frames;
  g_state = std::move(fresh);
  auto *net = g_live.net_module;
  const auto listen = g_live.listen;
  g_stream = Stream();
  g_live = Live();
  g_live.net_module = net;  // D8: loaded once and never unloaded.
  g_live.listen = listen;
  g_stream.path = g_rearm.stream_out;
  g_stream.patch_path = g_rearm.patch_out;
  g_meta.on = false;
  g_meta.configured = false;
#if SCENEWIRE_DEV_PATHS
  g_perf = Perf();
#endif
  g_hc_shadow_budget.clear();
  g_viewports.stream_live = false;
  g_viewports.node_route_calls = g_viewports.node_route_bound = 0;
  rs::shader_clock_reset_attachment();
  hooks_attachment_reset();
  live::carrier_registry().reopen();
  // Admission remains closed throughout rebuilding and calibration.
  attempt("attach");
  if (!g_state.standby || g_state.shadow.published() != ShadowVtable::Table::Standby) {
    attachment_detach();
    return false;
  }
  hooks_attachment_open();
  [[maybe_unused]] const bool attached = rs::canvas_texture_resolver_attach(g_state.calib, g_state.fp);
#if SCENEWIRE_DEV_PATHS
  if (attached) emit("canvas-texture-resolver.json", rs::canvas_texture_resolver_json());
#endif
  if (!attachment_callbacks(true)) {
    refuse("frame-callback-unavailable");
    attachment_detach();
    return false;
  }
  return true;
}

#if SCENEWIRE_DEV_PATHS
// Explicit state calls from the opt-in memory probe; no detached frame callback is installed.
void test_memory_snapshot() {
  if (env_string("GRC_TEST_MEMORY_ACCOUNTING") != "1") return;
  const auto phase = env_string("GRC_TEST_MEMORY_PHASE");
  static std::string previous;
  if (phase == previous || (phase != "lean" && phase != "armed" && phase != "detached")) return;
  previous = phase;
  const auto prefix = path_join(g_rearm.evidence_root, "memory-" + phase);
  const bool dumped = rs::dump_memory_info(prefix);
  JsonWriter json;
  json.object_begin();
  json.field("phase", phase);
  json.field("memory_dump_ok", dumped);
  json.field("detach_release_us", static_cast<int64_t>(g_detach_release_us));
  json.field("detach_release_count", static_cast<int64_t>(g_detach_release_count));
  accounting_fields(&json);
  json.object_end();
  emit_load("memory-" + phase + ".json", json.take());
}
#endif

int api_prepare_texture(const cap::Value::Object &options) {
  if (std::this_thread::get_id() != g_api_main) return 2;
  if (g_api->phase() != cap::State::Armed || g_stream.status != "open" ||
      !g_stream.basis || !g_stream.basis_config.drain) return 3;
  if (!g_stream.encoders_started) return 2;
  const auto field = options.find("rid");
  const auto *rid = field != options.end() ? std::get_if<std::int64_t>(&field->second.data) : nullptr;
  if (options.size() != 1 || rid == nullptr || *rid == 0) return 31;
  auto &pending = g_stream.basis_prepare_rids;
  const auto limit = static_cast<std::size_t>(std::max(1, g_stream.basis_config.encode_workers * 2));
  if (g_api->disarm_pending() || pending.size() >= limit ||
      std::find(pending.begin(), pending.end(), *rid) != pending.end()) return 44;
  pending.push_back(*rid);
  return 0;
}

bool api_request_presentation(const cap::PresentationOptions &options, std::string *detail) {
  const RootSizePolicy policy = g_presentation.policy;
  const std::array<std::int32_t, 2> size{options.width.value_or(0), options.height.value_or(0)};
  rs::RootInfo root;
  if (policy != RootSizePolicy::Observe) {
    if (!options.width || !options.height) {
      *detail = "width and height are required under the active root size policy";
      return false;
    }
    root = rs::root_query_run();
    if (!root.ok) {
      *detail = root.failed_step;
      return false;
    }
    if ((policy == RootSizePolicy::EnforceMinSize || root.content_scale_mode == 0) &&
        (size[0] != root.logical_size[0] || size[1] != root.logical_size[1])) {
      *detail = "presentation must equal the logical size under the active root settings";
      return false;
    }
  }

  if (policy == RootSizePolicy::Presentation) {
    if (!g_presentation.pending && size == g_presentation.size) {
      g_api->presentation_changed(g_api_arm.root_size, g_api_arm.session_id);
      return true;
    }
    if (!rs::root_resize_available(root, detail)) return false;
  }

  if (!g_presentation.pending && g_live.hub) g_live.hub->begin_presentation_change();
  g_presentation.pending = PresentationRequest{size, g_state.frames_total, rs::root_process_frame()};
  if (policy == RootSizePolicy::Presentation) {
    // Save our new minimum before Godot can synchronously run a size_changed handler.
    // Keep the original pre-arm minimum for disarm.
    g_rearm.min_set[0] = size[0];
    g_rearm.min_set[1] = size[1];
    rs::root_set_min_size(root, size[0], size[1], detail);
    // A size_changed handler may have synchronously accepted a newer request. Use its size
    // after set_min_size, and reapply it if it superseded us inside set_size.
    while (g_presentation.pending && !g_api->disarm_pending()) {
      const auto target = g_presentation.pending->size;
      rs::root_set_size(root, target[0], target[1]);
      if (!g_presentation.pending || target == g_presentation.pending->size) break;
    }
  }
  return true;
}

}  // namespace

namespace entry_impl {

namespace {
// Version 4's registration of a body, and its release. An addition answers with the handle that
// pictures name, above 0, and every refusal with its code, negated for an addition.
int64_t rigid3d_resource(cap::Rigid3dCall call, const cap::ReadRigid3d &read) {
  namespace scene = rs::rigid3d::scene;
  auto &resources = g_stream.rigid3d.resources;
  const uint64_t limit = g_stream.policy.max_payload_bytes;
  const char *why = "";
  if (call == cap::Rigid3dCall::Release) {
    return resources.release(read.handle()) ? 0 : g_api->refuse(31, "rigid3d-unknown-resource");
  }
  if (call == cap::Rigid3dCall::AddMesh) {
    const auto surfaces = read.mesh();
    if (!surfaces) return -g_api->refuse(31, "rigid3d-invalid-mesh");
    if (auto mesh = scene::make_mesh(*surfaces, limit, &why)) return resources.add(std::move(mesh));
    return -g_api->refuse(31, (std::string("rigid3d-invalid-mesh: ") + why).c_str());
  }
  const auto &formats = g_stream.policy.permitted_formats;
  if (std::find(formats.begin(), formats.end(), "RGBA8") == formats.end()) {
    return -g_api->refuse(31, "rigid3d-invalid-texture: the session does not permit RGBA8");
  }
  const auto data = read.texture();
  auto texture = data ? rs::rigid3d::materials::make_texture(data->width, data->height, data->data,
                                                             nullptr, scene::kMaxSide)
                      : nullptr;
  if (!texture) return -g_api->refuse(31, "rigid3d-invalid-texture");
  if (texture->body->identity_size() > limit) {
    return -g_api->refuse(31, "rigid3d-invalid-texture: larger than the session's payload limit");
  }
  return resources.add(std::move(texture));
}
}  // namespace

// The methods of cap::Rigid3dCall. `read` touches the argument only once the call is allowed.
int64_t api_rigid3d(cap::Rigid3dCall call, const cap::ReadRigid3d &read) {
  const int sign = call == cap::Rigid3dCall::AddMesh || call == cap::Rigid3dCall::AddTexture ? -1 : 1;
  if (std::this_thread::get_id() != g_api_main) return sign * g_api->refuse(2, "not-main-thread");
  if (!g_state.armed || g_api->phase() != cap::State::Armed || g_api->disarm_pending() ||
      !g_live.hub || g_stream.status != "open") return sign * g_api->refuse(3, "rigid3d-not-armed");
  auto &registration = g_stream.rigid3d;
  if (registration.sampling) return sign * g_api->refuse(44, "capture-sample-read-only");
  if (call != cap::Rigid3dCall::View) return rigid3d_resource(call, read);

  const uint64_t generation = registration.generation + (registration.world ? 0 : 1);
  std::shared_ptr<const rs::rigid3d::WorldBlock> world;
  std::string refusal = "rigid3d-invalid-view";
  if (g_rearm.rigid3d == 4) {
    const char *why = "";
    if (const auto view = read.v4()) {
      world = rs::rigid3d::scene::World::make(*view, registration.resources, generation,
                                              g_stream.policy.max_payload_bytes, &why);
      if (!world) refusal += std::string(": ") + why;
    }
  } else if (g_rearm.rigid3d == 3) {
    // The limit and the formats every session of this arm announces (the template's resources_info
    // of the same policy): a world checked against another limit would be dropped without a word.
    if (const auto view = read.v3()) {
      world = rs::rigid3d::materials::register_world(*view, generation,
                                                     g_stream.policy.max_payload_bytes,
                                                     g_stream.policy.permitted_formats,
                                                     registration.world.get());
    }
  } else if (const auto view = read.v1()) {
    world = rs::rigid3d::World::make(*view, generation);
  }
  ++registration.version;
  if (!world) {
    // Finish prior jobs before returning. No held picture can cross this boundary,
    // even if a new valid registration arrives in the same callback.
    g_live.hub->set_rigid3d_generation(0);
    registration.world.reset();
    g_stream.holdback.clear();
#if SCENEWIRE_DEV_PATHS
    registration.delayed.reset();
#endif
    return g_api->refuse(31, refusal.c_str());
  }
  if (!registration.world) {
    registration.generation = generation;
    g_live.hub->set_rigid3d_generation(generation);
  }
  registration.world = std::move(world);
  return 0;
}

cap::Value api_invoke(const std::string &method, const cap::Value::Object &options) {
  if (method == "set_static_texture") {
    if (std::this_thread::get_id() != g_api_main) return 2;
    if (!g_state.armed || g_api->phase() != cap::State::Armed || g_api->disarm_pending()) return 3;
    return g_stream.static_textures.set(g_stream.shader_policy, options, rs::flipbooks::bind_static_texture);
  }
  if (method == "prepare_texture") return api_prepare_texture(options);
  if (method == "mark_input_applied") {
    // render-stream.md "Input echo": the game's main-thread report of one delivered tag. The
    // hub ignores tags of no active viewer run; a malformed report does nothing.
    if (std::this_thread::get_id() == g_api_main && g_state.armed && g_live.hub) {
      if (const auto applied = cap::parse_input_applied(options)) {
        g_live.hub->mark_input_applied(applied->stream_id, applied->run, applied->seq,
                                       applied->verified, monotonic_ns());
      }
    }
    return cap::Value(std::int64_t(0));
  }
#if SCENEWIRE_DEV_PATHS
  if (method == "state" && std::this_thread::get_id() == g_api_main) test_memory_snapshot();
#endif
  cap::Value result;
  if (method == "state") result = api_state();
  else if (method == "detach") {
    const bool main = std::this_thread::get_id() == g_api_main;
    result = g_api->detach(options, attachment_detach, main && hooks_in_draw());
  } else if ((method == "attach" || method == "arm") && std::this_thread::get_id() == g_api_main &&
           (g_rearm.rigid3d_config_error || g_rearm.canvas2d_config_error)) {
    // Guard even an otherwise idempotent attach before it can rebuild standby.
    result = g_api->refuse(2, g_rearm.rigid3d_config_error ? g_rearm.rigid3d_config_error
                                                           : g_rearm.canvas2d_config_error);
  } else if (method == "attach") result = g_api->attach(options, attachment_attach);
  else if (method == "arm") result = g_api->arm(options, api_validate);
  else if (method == "set_presentation") {
    const bool main = std::this_thread::get_id() == g_api_main;
    result = g_api->set_presentation(options, api_request_presentation,
                                     main && (!g_stream.path.empty() || !g_stream.patch_path.empty()));
  } else result = g_api->disarm(options);
  if (std::this_thread::get_id() == g_api_main) {
    g_state.api_pending_arm = g_api->arm_pending();
    g_state.requests_queued_on_identity = g_api->requests_queued_on_identity();
    const bool accepted = method != "state" && std::get<std::int64_t>(result.data) == 0;
    if (accepted && method == "attach" && g_api->identity_waiting()) {
      // This is the first attachment: the identity event will publish its standby table.
      g_state.mode = "standby";
    }
    if (accepted && method == "arm" && g_api_fault == "api-early-armed") {
      cap::gd_capture_emit({"armed", {api_arm_info()}});
    }
    if (accepted && method == "disarm" && g_api->phase() == cap::State::Standby &&
        !g_state.decided) {
      g_state.standby = true;
      decide("standby", std::string());
    }
#if SCENEWIRE_DEV_PATHS
    api_evidence();
#endif
  }
  return result;
}

void api_flush() {
  if (!g_api->any()) return;
  const auto signals = g_api->take_signals();
  for (const auto &signal : signals) cap::gd_capture_emit(signal);
#if SCENEWIRE_DEV_PATHS
  // A picture notification alone must not start per-frame evidence collection.
  if (std::any_of(signals.begin(), signals.end(), [](const auto &signal) {
        return signal.name != "capture_selected";
      })) api_evidence();
#endif
}

}  // namespace entry_impl

}  // namespace grc
