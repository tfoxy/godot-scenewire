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
#include "rs_audio_cue.h"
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

namespace {

#if SCENEWIRE_DEV_PATHS
bool is_lower_hex64(const std::string &text) {
  if (text.size() != 64) {
    return false;
  }
  for (const char c : text) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

std::string live_json() {
  JsonWriter json;
  json.object_begin();
  json.field("schema", std::string("render-stream-live/1"));
  json.field("status", g_live.status);
  json.field_or_null("address", g_live.address);
  if (g_live.port < 0) {
    json.field_null("port");
  } else {
    json.field("port", g_live.port);
  }
  json.field_or_null("reason", g_live.reason);
  json.key("allowed_origins").array_begin();
  for (const std::string &origin : g_live.allowed_origins) {
    json.string(origin);
  }
  json.array_end();
  json.field("credit_window_max", static_cast<int64_t>(g_live.credit_window_max));
  json.field_or_null("listener_sabotage", g_live.listener_sabotage);
  json.field("live_coding", g_live.live_coding);  // W11t: GRC_LIVE_CODING as parsed
  json.field("http_encoding", g_live.serving.http_encoding);
  json.object_end();
  return json.take();
}
#endif

}  // namespace

namespace entry_impl {

void live_decided(const std::string &status, const std::string &reason) {
  g_live.status = status;
  g_live.reason = reason;
#if SCENEWIRE_DEV_PATHS
  emit("live.json", live_json());
#endif
  log_line("live: " + status + (g_live.address.empty() ? std::string() : " " + g_live.address) +
           (g_live.port >= 0 ? ":" + std::to_string(g_live.port) : std::string()) +
           (reason.empty() ? std::string() : " (" + reason + ")"));
}

#if SCENEWIRE_DEV_PATHS
// evidence/live-carriers.json, beside live.json, whose shape it
// leaves alone. Written at listen (or a failed start) and again at stop; never to the log.
void emit_live_carriers() {
  if (g_state.evidence_ready && g_live.carriers != nullptr) {
    emit("live-carriers.json", g_live.carriers->carriers_json());
  }
}
#endif

}  // namespace entry_impl

namespace {

#if SCENEWIRE_DEV_PATHS
// CAR8: the same file, rewritten atomically (temp file, then rename) so a reader never sees a
// torn document. live_drain calls it from the frame callback after any connection open or close,
// so a seat that dies keeps the counts as of its last connection change.
void refresh_live_carriers() {
  if (!g_state.evidence_ready || g_live.carriers == nullptr) return;
  const std::string path = path_join(g_state.evidence_dir, "live-carriers.json");
  const std::string tmp = path + ".tmp";
  if (!write_file(tmp, g_live.carriers->carriers_json()) || !grc::rs::replace_file(tmp, path)) {
    log_line("could not refresh " + path);
  }
}
#endif

}  // namespace

namespace entry_impl {

#if SCENEWIRE_DEV_PATHS
// evidence/live-tracks.json, only with tracks on; written at listen,
// atomically after any frame that opened or closed a track, and at stop.
void refresh_live_tracks() {
  if (!g_state.evidence_ready || g_live.tracks == nullptr || g_live.carriers == nullptr) return;
  rs::tracks::TrackHub::Extras extras;
  extras.max_tracks = static_cast<std::size_t>(g_live.max_tracks);
  extras.admitted_max = g_live.carriers->admitted_tracks_max();
  for (unsigned i = 0; i < 256; ++i) {
    const auto index = static_cast<std::uint8_t>(i);
    live::Carrier *c = g_live.carriers->carrier(index);
    if (c == nullptr) continue;
    rs::tracks::CarrierTracks ct;
    ct.name = c->name();
    // ws serves tracks; wt when started and its module sets GRC_NET_FEATURE_TRACKS (TRK3);
    // a consumer carrier cannot be judged.
    if (index == live::kCarrierWs) {
      ct.tracks = g_live.carriers->started(index);
    } else if (index == live::kCarrierWt) {
      ct.tracks = g_live.carriers->started(index) && live::net_module_serves_tracks(g_live.net_module);
    }
    extras.carriers.push_back(std::move(ct));
  }
  if (auto *audio = g_live.tracks->audio_hub()) {
    const auto path = path_join(g_state.evidence_dir, "live-audio.json");
    const auto tmp = path + ".tmp";
    if (!write_file(tmp, audio->json()) || !grc::rs::replace_file(tmp, path))
      log_line("could not refresh " + path);
  }
  const std::string path = path_join(g_state.evidence_dir, "live-tracks.json");
  const std::string tmp = path + ".tmp";
  if (!write_file(tmp, g_live.tracks->json(extras)) || !grc::rs::replace_file(tmp, path)) {
    log_line("could not refresh " + path);
  }
}
#endif

// GRC_LIVE_TRACKS and its knobs into g_live.track_config. True with
// tracks off (the pure path) or a valid grant; false with *why the typed refusal.
bool tracks_configure(std::string *why) {
  g_live.track_config = rs::tracks::TrackConfig();
  g_live.max_tracks = 0;
  if (!rs::tracks::parse_kinds(grc::rs::env("GRC_LIVE_TRACKS"), &g_live.track_config.kinds, why)) {
    return false;
  }
  const bool audio_granted = std::find(g_live.track_config.kinds.begin(), g_live.track_config.kinds.end(),
      rs::tracks::kKindAudio) != g_live.track_config.kinds.end();
  if (!audio::configure(audio_granted, &g_live.track_config.audio, why)) return false;
  const bool on = !g_live.track_config.kinds.empty();
  rs::tracks::Sabotage sabotage = rs::tracks::Sabotage::None;
  const bool track_sabotage = rs::tracks::parse_sabotage(g_live.listener_sabotage, &sabotage);
  const std::string inject = env_string("GRC_LIVE_TRACK_INPUT_INJECT");
  const bool input_granted = [] {
    for (const std::string &k : g_live.track_config.kinds) {
      if (k == rs::tracks::kKindInput) return true;
    }
    return false;
  }();
  if (!on) {
    if (track_sabotage) {
      *why = "sabotage " + g_live.listener_sabotage + " needs GRC_LIVE_TRACKS";
      return false;
    }
    // TRK6: a built-in injector asked for with no grant refuses rather than serving without it.
    if (!inject.empty() || !env_string("GRC_LIVE_TRACK_INPUT_CONFIG").empty()) {
      *why = "track-inject-invalid: GRC_LIVE_TRACK_INPUT_INJECT / GRC_LIVE_TRACK_INPUT_CONFIG need "
             "input in GRC_LIVE_TRACKS";
      return false;
    }
    return true;
  }
  const auto ranged = [why](const char *name, uint64_t def, uint64_t lo, uint64_t hi, uint64_t *out,
                            const char *reason) {
    if (!env_positive(name, def, out) || *out < lo || *out > hi) {
      *why = std::string(reason) + ": " + name + " (a decimal integer " + std::to_string(lo) + ".." +
             std::to_string(hi) + ")";
      return false;
    }
    return true;
  };
  uint64_t rate = 0;
  uint64_t keepalive = 0;
  if (!ranged("GRC_LIVE_MAX_TRACKS", 4, 1, kLiveMaxTracks, &g_live.max_tracks, "track-max-invalid") ||
      !ranged("GRC_LIVE_TRACK_RATE", 1000, 1, 10000, &rate, "track-rate-invalid") ||
      !ranged("GRC_LIVE_TRACK_KEEPALIVE_MS", 1000, 250, 30000, &keepalive, "track-keepalive-invalid")) {
    return false;
  }
  // TRK6 (Q6, Q8): GRC_LIVE_TRACK_INPUT_INJECT=reference makes the capture the `input` receiver.
  // The embedded injector is compiled and configured here, so a bad config refuses live whole.
  const std::string inject_config = env_string("GRC_LIVE_TRACK_INPUT_CONFIG");
  if (!inject.empty() && inject != "reference") {
    *why = "track-inject-invalid: GRC_LIVE_TRACK_INPUT_INJECT=" + inject + " (reference, or unset)";
    return false;
  }
  if (!inject.empty() && !input_granted) {
    *why = "track-inject-invalid: GRC_LIVE_TRACK_INPUT_INJECT=reference needs input in GRC_LIVE_TRACKS";
    return false;
  }
  if (inject.empty() && !inject_config.empty()) {
    *why = "track-inject-config-invalid: GRC_LIVE_TRACK_INPUT_CONFIG needs "
           "GRC_LIVE_TRACK_INPUT_INJECT=reference";
    return false;
  }
  if (inject.empty() && rs::tracks::sabotage_needs_inject(sabotage)) {
    *why = "sabotage " + g_live.listener_sabotage + " needs GRC_LIVE_TRACK_INPUT_INJECT=reference";
    return false;
  }
  // TRK5 (Q2, rs_track_caps.h): per-viewer HMAC capabilities instead of the shared credential.
  const std::string caps = env_string("GRC_LIVE_TRACK_CAPS");
  if (!caps.empty() && caps != "hmac") {
    *why = "track-caps-invalid: GRC_LIVE_TRACK_CAPS=" + caps;
    return false;
  }
  if (rs::tracks::sabotage_needs_caps(sabotage) && caps != "hmac") {
    *why = "sabotage " + g_live.listener_sabotage + " needs GRC_LIVE_TRACK_CAPS=hmac";
    return false;
  }
  // The hmac cap key reaches its consumer only as evidence/live-track-cap-key; nothing serves it
  // from memory, so it still needs the folder.
  if (caps == "hmac" && !g_state.evidence_ready) {
    *why = "track-caps-need-evidence-dir: GRC_LIVE_TRACK_CAPS=hmac needs GRC_EVIDENCE_DIR";
    return false;
  }
  if (!inject.empty()) {
    if (!live::gd_tracks_builtin_prepare(inject_config, sabotage == rs::tracks::Sabotage::InjectNoRelease,
                                         why)) {
      return false;
    }
    g_live.track_config.inject_mode = inject;
    g_live.track_config.inject_addon_sha256 = live::gd_tracks_builtin_addon_sha256();
  }
  g_live.track_config.rate_per_s = static_cast<uint32_t>(rate);
  g_live.track_config.burst = static_cast<uint32_t>(rate * 2);
  g_live.track_config.keepalive_ms = static_cast<uint32_t>(keepalive);
  g_live.track_config.sabotage = sabotage;
  g_live.track_config.caps = caps == "hmac" ? rs::tracks::CapsMode::Hmac : rs::tracks::CapsMode::Shared;
  return true;
}

// One credential per granted kind, after every live and track setting passed and after the view
// token, never equal to it. They live in memory (g_live.track_config; the audio one also behind the
// audio cue ABI's `credential` entry). With an evidence folder each is also written to
// evidence/live-track-<kind>-token, mode 0600. TRK5: with GRC_LIVE_TRACK_CAPS=hmac one key
// (written as evidence/live-track-cap-key, 64 lowercase hex, never equal to the view token)
// instead. The other mode's files are removed, so a consumer that finds a file finds the mode this
// run serves. Without an evidence folder nothing is written.
bool tracks_write_credentials(const std::string &view_token, std::string *why) {
  // The audio cue ABI's `credential` entry serves this arm's audio credential from memory; it is
  // replaced here, before the arm is reported armed, and empty unless this arm grants audio.
  grc::audio::cue_credential_clear();
  // With an evidence folder, consumers find the current arm's files at the stable evidence root.
  const std::string &evidence_root = g_rearm.evidence_root;
  const bool files = g_state.evidence_ready;
  const auto replace_credential = [files](const std::string &path, const std::string &secret) {
    if (!files) return true;
    const std::string tmp = path + ".tmp";
    if (rs::tracks::write_secret_file(tmp, secret) && grc::rs::replace_file(tmp, path)) {
      return true;
    }
    grc::rs::remove_file(tmp);
    return false;
  };
  const std::string key_path = path_join(evidence_root, "live-track-cap-key");
  if (g_live.track_config.caps == rs::tracks::CapsMode::Hmac) {
    std::string key;
    for (int attempt = 0; attempt < 4 && (key.empty() || rs::tracks::caps::key_to_hex(key) == view_token);
         ++attempt) {
      key = rs::tracks::caps::generate_key();
    }
    if (key.empty() || rs::tracks::caps::key_to_hex(key) == view_token ||
        !replace_credential(key_path, rs::tracks::caps::key_to_hex(key))) {
      *why = "track-token-write-failed: " + key_path;
      return false;
    }
    for (const std::string &kind : g_live.track_config.kinds) {
      if (files) grc::rs::remove_file(path_join(evidence_root, "live-track-" + kind + "-token"));
    }
    g_live.track_config.cap_key = key;
    g_live.track_config.view_token = view_token;
    return true;
  }
  if (files) grc::rs::remove_file(key_path);
  for (const std::string &kind : g_live.track_config.kinds) {
    std::string credential;
    for (int attempt = 0; attempt < 4 && (credential.empty() || credential == view_token); ++attempt) {
      credential = rs::tracks::generate_credential();
    }
    const std::string path = path_join(evidence_root, "live-track-" + kind + "-token");
    if (credential.empty() || credential == view_token || !replace_credential(path, credential)) {
      *why = "track-token-write-failed: " + path;
      return false;
    }
    g_live.track_config.credentials[kind] = credential;
  }
  const auto audio = g_live.track_config.credentials.find(rs::tracks::kKindAudio);
  if (audio != g_live.track_config.credentials.end() &&
      !grc::audio::cue_credential_set(view_token.data(), view_token.size(), audio->second.data(),
                                      audio->second.size())) {
    *why = "track-token-write-failed: audio credential";
    return false;
  }
  g_live.track_config.view_token = view_token;
  return true;
}

// At arm, right after the vptr store: validates the sabotage environment,
// opens the recordings, enables the mirror, runs the root query and the
// root-size policy, and writes the session records. A refusal or an open
// failure leaves the mirror off and publishes nothing; arming itself is
// unaffected.
// CAR6 (rs_carrier_ext.h): destroys every registered consumer carrier the set did not take.
void ext_carriers_drop_unstarted() {
  for (live::RegisteredCarrier &r : g_live.registered) {
    log_line("live: carrier " + r.name + " (index " + std::to_string(r.index) +
             ") registered but not started (GRC_LIVE_CARRIERS does not list it, or live is off)");
    r.vtable.destroy(r.vtable.self);
  }
  g_live.registered.clear();
}

// Drains the server's events into the hub (frame callback, main thread).
void live_drain(uint64_t frame) {
  if (g_live.hub == nullptr || g_live.carriers == nullptr || g_live.stopped || g_live.closing) {
    return;
  }
  g_live.hub->sync();  // HC5: the previous callback's formation jobs, completed first
#if SCENEWIRE_DEV_PATHS
  bool connections_changed = false;
#endif
  for (const live::Event &event : g_live.carriers->take_events()) {
#if SCENEWIRE_DEV_PATHS
    if (event.kind == live::Event::Opened || event.kind == live::Event::Closed) connections_changed = true;
#endif
    if (event.kind == live::Event::HttpGet && event.method == "OPTIONS") {
      // G7n: a CORS preflight the server answered (204), counted per host (and, with one
      // connection open, per connection) apart from GETs, and logged as an http-get hook-log line
      // with method OPTIONS.
      ++g_live.serving.preflights;
      [[maybe_unused]] const uint32_t conn = g_live.hub->on_http_get(event.hash, event.http_status, 0, event.t_ns,
                                                    frame, /*preflight=*/true);
#if SCENEWIRE_DEV_PATHS
      rs::TapContext ctx;
      ctx.frame = frame;
      ctx.t_ns = event.t_ns;
      ctx.main_thread = false;
      rs::resource_log().serve_event(ctx, "http-get", is_lower_hex64(event.hash) ? event.hash : "",
                                     0, nullptr, conn, event.http_status, false, "OPTIONS");
#endif
      continue;
    }
    if (event.kind == live::Event::OriginRejected) {
      // G7n: a 403 for a foreign Origin, on any route. Like AuthRejected, it never reached a
      // connection the hub tracks; the log line is the host-side evidence.
      ++g_live.serving.origin_rejected;
      log_line("live: 403 origin " + event.origin + " " + event.method + " " + event.route);
      continue;
    }
    if (event.kind == live::Event::HttpGet) {
      // G2c2: one resource GET the server answered on its I/O thread, attributed to the
      // connection streaming at the time and logged (http-get) with the I/O thread's time.
      ++g_live.serving.http_gets;
      if (event.http_status == 200) {
        if (g_live.tracks && g_live.tracks->audio_hub()) {
          const auto asset = audio::godot_assets().get(event.hash, audio::now_us());
          if (asset.bytes) g_live.tracks->audio_hub()->asset_served(event.hash, asset.codec, event.bytes);
        }
        g_live.serving.http_bytes += event.bytes;
        g_live.serving.http_coded_bytes += event.coded_bytes;
        if (event.coding == "zstd") ++g_live.serving.http_gets_zstd;
        if (event.coding == "gzip") ++g_live.serving.http_gets_gzip;
      } else {
        ++g_live.serving.http_errors;
      }
      [[maybe_unused]] const uint32_t conn =
          g_live.hub->on_http_get(event.hash, event.http_status, event.bytes, event.t_ns, frame);
#if SCENEWIRE_DEV_PATHS
      rs::TapContext ctx;
      ctx.frame = frame;
      ctx.t_ns = event.t_ns;
      ctx.main_thread = false;
      rs::resource_log().serve_event(ctx, "http-get", is_lower_hex64(event.hash) ? event.hash : "",
                                     event.bytes, nullptr, conn, event.http_status, false, nullptr,
                                     event.http_status == 200 && g_live.http_coding_on
                                         ? event.coding.c_str()
                                         : nullptr,
                                     event.coded_bytes);
#endif
      continue;
    }
    if (event.kind == live::Event::AuthRejected) {
      // G2e: a WebSocket upgrade refused for a missing or wrong bearer token. The connection
      // never reached Opened, so the hub has nothing to track; log the 401 itself (never the
      // token, which this event does not even carry) so a sabotage leg has host-side evidence
      // that the server actually answered 401, not merely that the receiver failed to connect.
      log_line("live: 401 unauthorized upgrade (missing or wrong bearer token)");
      continue;
    }
    // a track connection never reaches the view Hub, which would
    // map its unknown subprotocol to a view version and send it a session.
    if (g_live.tracks != nullptr && g_live.tracks->claims(event)) {
      g_live.tracks->on_event(event, monotonic_ns());
      continue;
    }
    g_live.hub->on_event(rs2::to_live_event(event), frame);
  }
#if SCENEWIRE_DEV_PATHS
  if (connections_changed) refresh_live_carriers();
#endif
  if (g_live.tracks != nullptr) {
    g_live.tracks->tick(monotonic_ns());  // hello timeout, idle, the host's keepalives
#if SCENEWIRE_DEV_PATHS
    if (g_live.tracks->take_changed()) refresh_live_tracks();
#endif
  }
}

// Close the remaining connections before stopping the carriers. Runs on main.
void live_close_begin() {
  live_drain(g_state.frames_total);
  g_live.hub->close_open(g_state.frames_total);
  if (g_live.tracks != nullptr) {
    // TRK1 (Q5): a track that opened during the linger ends before the carriers stop.
    g_live.tracks->close_all(1001, "stream-ended");
    g_live.tracks->stop_audio();
  }
}

// Write the final carrier and connection evidence after all carrier stops have completed.
void live_close_finish() {
#if SCENEWIRE_DEV_PATHS
  if (g_live.carriers != nullptr) {
    emit_live_carriers();
  }
  refresh_live_tracks();
#endif
  live::gd_tracks_detach();  // TRK2: the hub is never called again; queued closes still flush
  g_live.stopped = true;
  g_live.ending = false;
  if (g_live.served != nullptr) {
    const rs::ServedResources::Totals totals = g_live.served->totals();
    g_live.serving.pinned = totals.pinned;
    g_live.serving.retired = totals.retired;
    g_live.serving.retired_unpinned = totals.retired_unpinned;
    g_live.serving.retained_max = totals.retained_max;
    g_live.serving.retained_bytes_max = totals.retained_bytes_max;
    g_live.serving.retained_end = g_live.served->retained();
    g_live.serving.retained_bytes_end = g_live.served->retained_bytes();
    // TDR: the bodies are coded where they were built (evidence/at-rest.json); the serving side
    // only inflates, for a GET or carrier request that does not take the stored coding.
    const rs::RestStats rest = rs::rest_stats();
    const rs::RestStats::Inflate &get = rest.inflate[static_cast<std::size_t>(rs::InflateSite::Get)];
    g_live.serving.at_rest = rs::rest_coding_token(g_stream.rest.coding);
    g_live.serving.identity_inflates = get.count;
    g_live.serving.identity_inflate_bytes = get.identity_bytes;
    g_live.serving.identity_inflate_ns = get.ns;
    g_live.serving.siblings_made = rest.sibling.made;
    g_live.serving.sibling_misses = rest.sibling.misses;
    g_live.serving.sibling_streamed = rest.sibling.streamed;
    g_live.serving.dropped_hash = g_live.served->dropped_hash();
    g_live.serving.corrupted_hash =
        g_stream.store != nullptr ? g_stream.store->corrupted_hash() : std::string();
    log_line("live: resources http_gets=" + std::to_string(g_live.serving.http_gets) +
             " http_bytes=" + std::to_string(g_live.serving.http_bytes) +
             " http_coded_bytes=" + std::to_string(g_live.serving.http_coded_bytes) +
             " http_errors=" + std::to_string(g_live.serving.http_errors) +
             " pinned=" + std::to_string(totals.pinned) + " retired=" +
             std::to_string(totals.retired) + " (unpin " +
             std::to_string(totals.retired_unpinned) + ") retained_max=" +
             std::to_string(totals.retained_max) +
             " retained_bytes_max=" + std::to_string(totals.retained_bytes_max));
  }
#if SCENEWIRE_DEV_PATHS
  emit("live-summary.json",
       g_live.hub->summary_json(g_live.served != nullptr ? &g_live.serving : nullptr));
  if (g_meta.host.stats().ever_on) {
    emit("item-meta.json", g_meta.host.stats_json());  // TAG1: the host's resolution cost
  }
#endif
  g_meta.host.set_union(rs::item_meta::Request(), 0);
  g_meta.on = false;
  for (const rs2::ConnectionSummary &s : g_live.hub->summaries()) {
    log_line("live: connection " + std::to_string(s.connection) + " stream " + s.stream_id +
             " offered=" + std::to_string(s.frames_offered) +
             " formed=" + std::to_string(s.transactions) + " sent=" + std::to_string(s.sent) +
             " dropped=" + std::to_string(s.dropped) + " coalesced=" +
             std::to_string(s.coalesced) + " acks=" + std::to_string(s.acks[0]) + "/" +
             std::to_string(s.acks[1]) + "/" + std::to_string(s.acks[2]) +
             " bytes_sent=" + std::to_string(s.bytes_sent) +
             " credit_rtt_us p50/p95=" + std::to_string(s.credit_rtt_us.median) + "/" +
             std::to_string(s.credit_rtt_us.p95) + " close=" + std::to_string(s.close_code) +
             " by " + s.closed_by);
  }
  g_live.status = "closed";
}

void live_hold_config() {
  if (g_live_hold.checked) {
    return;
  }
  g_live_hold.checked = true;
  if (!env_positive("GRC_LIVE_HOLD_RECOVERY_FRAMES", 0, &g_live_hold.recovery_frames)) {
    log_line("live: hold: ignoring an invalid GRC_LIVE_HOLD_RECOVERY_FRAMES (a positive count)");
    g_live_hold.recovery_frames = 0;
  }
  if (!env_positive("GRC_LIVE_HOLD_MS", 10000, &g_live_hold.cap_ms)) {
    log_line("live: hold: ignoring an invalid GRC_LIVE_HOLD_MS (a positive ms)");
    g_live_hold.cap_ms = 10000;
  }
  if (g_live_hold.recovery_frames != 0) {
    log_line("live: hold: recoveries after " + std::to_string(g_live_hold.recovery_frames) +
             " pending frames, cap " + std::to_string(g_live_hold.cap_ms) + " ms");
  }
  const char *raw = grc::rs::env("GRC_LIVE_HOLD_WINDOWS");
  if (raw == nullptr || *raw == '\0') {
    return;
  }
  std::string spec(raw);
  std::size_t at = 0;
  while (at <= spec.size()) {
    std::size_t comma = spec.find(',', at);
    if (comma == std::string::npos) {
      comma = spec.size();
    }
    std::string item = spec.substr(at, comma - at);
    const std::size_t colon = item.find(':');
    if (colon != std::string::npos) {
      item = item.substr(colon + 1);
    }
    const std::size_t dash = item.find('-');
    char *end_from = nullptr;
    char *end_to = nullptr;
    const std::string from_text = dash == std::string::npos ? "" : item.substr(0, dash);
    const std::string to_text = dash == std::string::npos ? "" : item.substr(dash + 1);
    const unsigned long long from = std::strtoull(from_text.c_str(), &end_from, 10);
    const unsigned long long to = std::strtoull(to_text.c_str(), &end_to, 10);
    if (from_text.empty() || to_text.empty() || *end_from != '\0' || *end_to != '\0' || from > to) {
      log_line("live: hold: ignoring GRC_LIVE_HOLD_WINDOWS (want [<step>:]<from>-<to>,...): " +
               spec);
      g_live_hold.windows.clear();
      return;
    }
    g_live_hold.windows.emplace_back(from, to);
    at = comma + 1;
  }
  log_line("live: hold: " + std::to_string(g_live_hold.windows.size()) + " windows, cap " +
           std::to_string(g_live_hold.cap_ms) + " ms");
}

// One phase of the hold at `frame`: drains until no lagging connection is blocked on credit
// (`credit`), or none lags at all, or the cap runs out. Logs only a phase that actually waited.
// `drain_frame` stamps what arrives meanwhile: `frame` before the publish (as the callback's own
// drain does), `frame + 1` after it -- without the hold those events would have been drained at
// the next callback, so a GET for a payload this callback's send named stays after that send
// (gets-advertised) -- except at a single-frame (quit) window, after which only live_finish's
// drain at `frame` follows.
void live_hold_phase(uint64_t frame, uint64_t from, bool credit, uint64_t drain_frame) {
  const auto done = [&]() {
    const rs2::Hub::HoldView v = g_live.hub->hold_view(from, monotonic_ns());
    return credit ? v.blocked == 0 : v.lagging == 0;
  };
  if (done()) {
    return;
  }
  const uint64_t start_ns = monotonic_ns();
  const uint64_t deadline_ns = start_ns + g_live_hold.cap_ms * 1000000ull;
  bool ok = false;
  while (!(ok = done()) && !g_live.stopped && monotonic_ns() < deadline_ns) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    live_drain(drain_frame);
  }
  log_line("live: hold: held frame " + std::to_string(frame) + " (window from " +
           std::to_string(from) + ") " + std::to_string((monotonic_ns() - start_ns) / 1000000ull) +
           " ms " + (credit ? "for credit" : "for an apply") + ", " +
           (ok ? std::string("released") : std::string("timed out")));
}

}  // namespace entry_impl

}  // namespace grc
