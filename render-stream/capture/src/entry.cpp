#include "rs_platform.h"
#include "rs_dev_paths.h"
#include "rs_texture_preview_producer.h"
#include "rs_detach_release.h"
// GDExtension entry point and the arming decision.
//
// Nothing is written into the engine's memory until every check in
// `calib.h` has passed and `GRC_MODE=arm` was asked for. `validate` runs the
// identical checks and writes the identical evidence, but never touches the
// vptr.
//
// An armed capture publishes render-stream/24 recordings to GRC_STREAM_OUT and
// GRC_STREAM_PATCH_OUT when set.
// The shader source policy GRC_SHADER_POLICY (source | params | parametersOnly | exclude, default source) is read
// at arm and declared in the session's `materials`: GRC_STREAM_OUT is
// the `full`-encoding file sink, GRC_STREAM_PATCH_OUT the `patch`-encoding
// one; either or both.
// The canvas mirror is enabled and the root viewport queried right after the
// vptr store, a session record is written to each sink at arm (same
// session_id, one stream_id per sink), then one transaction per sink per
// armed frame callback from ONE mirror snapshot, and each sink's end record
// exactly once at disarm or shutdown. With neither set the mirror stays off
// and the hooks behave as at gate -1.
//
// Sabotage (GRC_SABOTAGE / GRC_SABOTAGE_FRAME / GRC_SABOTAGE_OP, validated by
// rs2::parse_sabotage; a refusal publishes nothing): omit-update and omit-op
// act in the mirror, as do G4e2's perturb-glyph, G5d's perturb-vertex and G55d's
// perturb-shader, freeze-frame,
// perturb-transform and
// patch-drop-item in
// the publisher, drop-message (G1c2), ignore-credit and stale-coalesce (G1d)
// in the live hub; G2b2's stale-texture in the publisher, wrong-hash in the
// resource store and spurious-texture-update in the mirror at the frame
// callback.
//
// The root-size policy GRC_ROOT_SIZE (observe | enforce-min-size;
// presentation:<W>x<H>) is applied at arm
// between the root query and the session record. What it saw and did goes on the wire -- the session's
// `viewport` object and blocks, read after the policy; the session-level
// `degenerate-host-size` entry whenever host_size_status != match; the sticky
// failure `root-size-enforce-failed` when enforce-min-size could not make it
// match -- and, as at G1a, to evidence/root.json
// (render-stream-root-geometry/1).
//
// Live delivery: GRC_LIVE_LISTEN
// (127.0.0.1:<port> or [::1]:<port>; port 0 = ephemeral; with GRC_LIVE_EXPOSE=lan, CAR2,
// Also 0.0.0.0, :: or a host IP, which then requires GRC_LIVE_AUTH=token
// and a non-empty GRC_LIVE_ALLOWED_ORIGINS: expose-invalid, lan-needs-token, lan-needs-origins;
// the exposure is recorded in evidence/live-carriers.json, never in live.json) also enables the
// mirror and the root query, with or without file sinks, and starts the rs_ws
// server (own I/O thread) at arm; evidence/live.json says what the listener
// became (render-stream-live/1). Each frame callback drains the server's
// events into the live hub (rs_live.h) and, when a connection can take a
// transaction, hands it the same published copy the file sinks got. Nothing
// on the main thread waits on a socket. GRC_LIVE_TAP_DIR,
// GRC_LIVE_MAX_MESSAGE_BYTES and GRC_LIVE_HELLO_TIMEOUT_MS configure the hub;
// the live sabotages (drop-message, ignore-credit, stale-coalesce) need
// GRC_LIVE_LISTEN. At shutdown or disarm every
// streaming connection gets its end record; the host then lingers up to 1.5 s
// for the receivers to close after reading it (a Godot client loses messages
// that arrive together with a close frame), closes the rest with 1000, stops
// the server with a 2-second flush budget and writes
// evidence/live-summary.json. At shutdown the linger blocks (the game is
// quitting); after a disarm it runs across the following frame callbacks, so
// the simulation never waits on a socket.
//
// Carriers: the hub's transport is a CarrierSet
// (rs_carrier_set.h) whose `ws` carrier (index 0) is that rs_ws server, so connection ids, logs
// and taps are unchanged. GRC_LIVE_CARRIERS (comma list, default `ws`) names the carriers to
// start (`carriers-invalid` for a malformed list, `carrier-unregistered` for a name neither
// built in nor registered). GRC_LIVE_MAX_CONNECTIONS (1..64, default 1) is a total across carriers.
// evidence/live-carriers.json (render-stream-live-carriers/1) records each carrier at listen, rewrites
// atomically on every connection open or close (CAR8), and again at stop. The per-connection
// `carrier` is a field of each `open` line in the live log, live.jsonl (rs_live.cpp).
//
// Tracks: GRC_LIVE_TRACKS (a comma list of kinds; `/1` builds
// `input`) opens render-stream-track.1 connections on the same listener, admitted from their own
// pool (GRC_LIVE_MAX_TRACKS, 1..64, default 4), each authorized by its kind's credential (never
// the view token), kept in memory and served for `audio` by the audio cue ABI's `credential`
// entry; with GRC_EVIDENCE_DIR also written to evidence/live-track-<kind>-token (mode 0600).
// live_drain hands every track connection to rs::tracks::TrackHub (rs_tracks.h) before the view
// Hub sees it; the hub never parses a payload. GRC_LIVE_TRACK_RATE (1..10000/s, burst twice it) and
// GRC_LIVE_TRACK_KEEPALIVE_MS (250..30000) tune it; a bad setting refuses live as a whole
// (tracks-invalid, tracks-reserved, track-*-invalid, track-caps-need-evidence-dir,
// track-token-write-failed). evidence/live-tracks.json (render-stream-live-tracks/1) is written
// at listen, after any frame that opened or closed a track, and at stop. Unset: nothing changes
// (T3) -- no track subprotocol, no config key, no token file, no live-tracks.json. Sabotages
// (GRC_SABOTAGE, need GRC_LIVE_TRACKS): track-view-token-accepted, track-rate-off,
// track-grant-ignored, track-no-release. TRK2: a script receives a kind through the
// RenderStreamTrack class (rs_tracks_gd.h), whose registry may be bound before the arm and whose
// signals are delivered at the end of each frame callback; with nothing bound every track is
// refused track-no-receiver.
//
// WebTransport: `wt` in GRC_LIVE_CARRIERS loads the net
// module (rs_net_module.h: GRC_LIVE_NET_MODULE, else librender_stream_net.so beside this .so;
// `net-module-missing` / `net-module-abi` when it cannot) and starts carrier `wt` (index 1,
// render-stream-wt/1) on GRC_LIVE_WT_LISTEN (UDP <host>:<port>, same syntax and exposure rule as
// GRC_LIVE_LISTEN, `wt-listen-invalid` when malformed; default GRC_LIVE_LISTEN's host and port).
// GRC_LIVE_WT_CERT=self (default: a generated ECDSA P-256 certificate, 14 days, its SHA-256 in
// evidence/live-cert-sha256 when GRC_EVIDENCE_DIR is set) or tls (the consumer's pair: PEM paths
// in GRC_LIVE_TLS_CERT/GRC_LIVE_TLS_KEY or PEM text in GRC_LIVE_TLS_CERT_PEM/GRC_LIVE_TLS_KEY_PEM;
// each pair both or neither, never both pairs; `tls-config-invalid` otherwise, naming variables,
// never their values). GRC_LIVE_WT_CONGESTION=cubic (default, also when empty) or bbr picks the
// congestion controller of what `wt` sends; another value fails `wt` with `carrier-config-invalid`,
// and a net module that predates the setting keeps cubic (logged). live-carriers.json records the
// controller in force as `wt`'s congestion. Without `wt` or a pair nothing new is loaded. The PEM
// text is read again at every arm (the environment is never unset); the capture's copies are
// zeroed once the carriers have started.
//
// wss: either pair also loads the net
// module (with or without `wt`) and turn `ws` into ws+wss on its one port: a connection whose
// first byte is a TLS handshake record runs through the module's TLS session (the upgrade and
// every resource GET then are wss/https); plaintext is served only to loopback peers and refused
// from any other (`tls-required`: 403, closed). A pair the module refuses is `tls-config-invalid`.
// evidence/live-carriers.json records `ws` as tls `consumer` with the leaf's cert_sha256.
// GRC_LIVE_LAN_PLAINTEXT=allow (D12, needs GRC_LIVE_EXPOSE=lan; any other non-empty value, or
// `allow` without lan, is `lan-plaintext-invalid`) serves plaintext from LAN peers too, for a
// consumer's plain-http LAN pages beside its https ones; live-carriers.json records `ws`'s
// `lan_plaintext`. Without a pair it changes nothing (nothing is sniffed).
//
// Textures: whenever a stream is enabled,
// texture_2d_create and texture_2d_update copy the Image bytes into a GRT1
// payload and hash it on the calling thread before forwarding, and every
// texture-related call is written to evidence/resources.jsonl
// (render-stream-resource-log/1, rs_resource_log.h), drained at each frame
// callback. GRC_RESOURCE_FORMATS (see parse_format_policy) and
// GRC_RESOURCE_MAX_PAYLOAD_BYTES (default 64 MiB) are read at arm; an invalid
// value, or an engine without the Image binds and image_ptr
// (image-access-unavailable), refuses to publish.
//
// Resources:
// the mirror keeps every texture's payload, and each published snapshot names
// the versions it needs. GRC_RESOURCE_INLINE_MAX_BYTES (default 0) is the
// largest payload a file sink carries in band as a `resource` record; every
// larger `ok` payload goes to the content-addressed store directory
// GRC_RESOURCE_STORE_DIR (absolute), required whenever a file sink is open and
// delivery is not inline (refused as resource-store-missing). A store write
// failure ends the stream (resource-store-failed), as does more retained
// payload than GRC_RESOURCE_BUDGET_BYTES (default 512 MiB;
// resource-budget-exceeded): both land in result.json `stream.reason`.
//
// Live resources:
// every live connection declares the configured policy with fetch
// http (`/resources/sha256/`); GRC_RESOURCE_INLINE_MAX_BYTES above 1 MiB is
// refused with GRC_LIVE_LISTEN. The server's ResourceSource is a
// ServedResources (rs_resource_store.h): at each frame callback the published
// snapshot's payloads (and any stale-coalesce copy) are pinned before the hub
// sends, and after the sends everything that is neither in that snapshot nor
// in a connection's base (its last sent transaction) is retired; pins,
// retirements and every GET the server answered go to the hook log
// (`pin`, `retire`, `http-get`), and the retained bytes count against the
// budget. Sabotages unpin and drop-resource (both need GRC_LIVE_LISTEN) act
// there, and wrong-hash serves the store's corrupted copy.
//
// Unknown items: GRC_UNKNOWN_ITEM is `strict` (default, also
// when unset or empty) or `skip`, read at arm with the other stream policies; any other value
// refuses to publish, as an invalid GRC_ROOT_SIZE does. `skip` is a diagnostic opt-in for hosts
// that arm late: the mirror withholds unknown canvas/item RIDs and the subtrees under them instead
// of failing every transaction with `pre-existing-object`, the session declares
// `unknown_item_policy: "skip"`, every transaction carries `unknown_items`, and result.json
// `stream.unknown_items` holds the final counters.
//
// Authorization: GRC_LIVE_AUTH is `none` (default) or `token`, read
// only with GRC_LIVE_LISTEN. `token` generates 32 random bytes as 64 lowercase hex (handed to API
// consumers in the `armed` info), writes them to evidence/live-token (mode 0600) when
// GRC_EVIDENCE_DIR is set, declares the session's
// `resources.auth: "bearer"`, and requires the token in the viewer hello and on every resource GET.
// The listener offers render-stream.24. Its hello carries the token so browser clients can
// authenticate without setting an Authorization header on the WebSocket upgrade.
// GRC_LIVE_ALLOWED_ORIGINS (a comma list of exact scheme://host:port origins, default empty;
// anything else refuses the listener as `origin-config-invalid`) is the Origin allowlist: a
// request carrying any other Origin gets 403 on every route, logged to stdout.log as
// `live: 403 origin <origin> ...` (an OriginRejected event), and an allowed origin's resource
// GETs and preflights speak CORS. A preflight is an http-get hook-log line with
// "method":"OPTIONS". GRC_LIVE_CREDIT_WINDOW_MAX (1..8, default 8) caps the hello's window.
// Listener sabotages (GRC_SABOTAGE, all need
// GRC_LIVE_LISTEN): no-cors (no Access-Control-* header at all), accept-any-origin (the
// allowlist is ignored), token-ignored (a wrong /7 hello token is not refused; needs
// GRC_LIVE_AUTH=token) and window-overrun (G7q: from GRC_SABOTAGE_FRAME on, default 1, every
// connection keeps publishing at each due tick past its effective credit window), and
// coding-wrong-prefix (needs GRC_LIVE_CODING=zstd-base; the first based transaction
// at or after GRC_SABOTAGE_FRAME is coded against its base plus one byte),
// and predict-stale (the first patch at or after GRC_SABOTAGE_FRAME is predicted
// from H2 as if it were H1),
// and zr-overrun / zr-short-run (W13r: the same, but that patch carries the writer sabotage's
// zero-run tokens instead).
// GRC_LIVE_CODING (W11t) = zstd-base (default) | zstd | off: the coding a /11 hello that offers
// `live_coding` gets; nothing below /11 is coded. They act on the listener only, never on a record, so the
// wire declares no sabotage for them (the session's `sabotage` stays null): evidence/live.json
// carries `listener_sabotage` instead.

#include <sstream>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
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

namespace {

// GRC_SWAP_CYCLE=<armed>:<idle>:<n>[:control], read once at SCENE initialisation.
void swap_cycle_configure() {
  const std::string spec = env_string("GRC_SWAP_CYCLE");
  if (spec.empty()) return;
  uint64_t v[3] = {0, 0, 0};
  std::size_t at = 0;
  bool ok = true;
  for (int i = 0; i < 3 && ok; ++i) {
    const std::size_t end = spec.find(':', at);
    const std::string part = spec.substr(at, end == std::string::npos ? std::string::npos : end - at);
    ok = !part.empty() && part.size() <= 9 &&
         std::all_of(part.begin(), part.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (ok) v[i] = std::strtoull(part.c_str(), nullptr, 10);
    at = end == std::string::npos ? spec.size() + 1 : end + 1;
  }
  const std::string rest = at <= spec.size() ? spec.substr(at) : std::string();
  ok = ok && v[0] > 0 && v[2] > 0 && (rest.empty() || rest == "control");
  if (!ok) {
    log_line("init: ignoring an invalid GRC_SWAP_CYCLE=" + spec +
             " (expected <armed>:<idle>:<n>[:control], armed and n >= 1)");
    return;
  }
  g_swap.on = true;
  g_swap.armed = v[0];
  g_swap.idle = v[1];
  g_swap.cycles = v[2];
  g_swap.control = rest == "control";
#if SCENEWIRE_DEV_PATHS
  g_swap.phase_cpu_mark = g_perf.main_thread_clock.mark();
#endif
  // A born capture starts armed (its first arm is the env's); a standby one starts idle.
  g_swap.idle_phase = g_state.mode != "arm" || g_swap.control;
  log_line("init: swap-cycle armed=" + std::to_string(v[0]) + " idle=" + std::to_string(v[1]) +
           " cycles=" + std::to_string(v[2]) + (g_swap.control ? " control" : ""));
}

}  // namespace

namespace entry_impl {

void on_startup() { attempt("startup"); }

// LS3: what a GRC_REARM_FAULT sabotage kept alive goes at shutdown, hubs first (their Former
// threads), then the carrier sets that served them.
void rearm_kept_release() {
  g_rearm.kept_hubs.clear();
  g_rearm.kept_carriers.clear();
  g_rearm.kept_tls.clear();
  g_rearm.kept_served.clear();
}

namespace {
void *scene_callback_target = nullptr;
}
bool root_exit_connected = false;

bool scene_frame_callback(bool connect) {
  void *loop = nullptr;
  if (!call_object_getter(method_bind("Engine", "get_main_loop", 1016888095LL),
                          singleton_object("Engine"), &loop) || !loop) return false;
  void *tree = cast_to(loop, "SceneTree");
  ObjectCallable callback(scene_callback_target, "_rs_process_frame");
  if (!tree || !callback.ptr()) return false;
  StringName signal("process_frame");
  const std::int64_t flags = 0;
  const void *args[] = {signal.ptr(), callback.ptr(), &flags};
  auto bind = connect ? method_bind("Object", "connect", 1469446357LL)
                      : method_bind("Object", "disconnect", 1874754934LL);
  if (!bind) return false;
  std::int64_t result = 0;
  g_iface.object_method_bind_ptrcall(bind, tree, args, connect ? &result : nullptr);
  return result == 0;
}

}  // namespace entry_impl

namespace {

// GRC_LOW_PROCESSOR_SLEEP_USEC=<usec> sets
// OS.low_processor_usage_mode_sleep_usec (the project default is 6900). A headless host cannot
// draw, so OS::add_frame_delay sleeps at least that long per frame whatever --max-fps says, which
// caps it near 145 fps; the fast-frame legs set 0 so `--max-fps N` alone paces the host. Unset,
// nothing is called.
void apply_low_processor_sleep() {
  const char *value = grc::rs::env("GRC_LOW_PROCESSOR_SLEEP_USEC");
  if (value == nullptr || *value == '\0') {
    return;
  }
  uint64_t usec = 0;
  if (!env_non_negative("GRC_LOW_PROCESSOR_SLEEP_USEC", 0, &usec) || usec > 1000000) {
    log_line("init: ignoring an invalid GRC_LOW_PROCESSOR_SLEEP_USEC (0..1000000)");
    return;
  }
  void *os = singleton_object("OS");
  // OS.set_low_processor_usage_mode_sleep_usec(int usec): void (extension_api.json hash).
  GDExtensionMethodBindPtr bind =
      method_bind("OS", "set_low_processor_usage_mode_sleep_usec", 1286410249);
  if (os == nullptr || bind == nullptr || g_iface.object_method_bind_ptrcall == nullptr) {
    log_line("init: GRC_LOW_PROCESSOR_SLEEP_USEC: OS.set_low_processor_usage_mode_sleep_usec "
             "unavailable");
    return;
  }
  const int64_t arg = static_cast<int64_t>(usec);  // ptrcall passes every int as int64
  const GDExtensionConstTypePtr args[1] = {&arg};
  g_iface.object_method_bind_ptrcall(bind, os, args, nullptr);
  log_line("init: low_processor_usage_mode_sleep_usec=" + std::to_string(usec));
}

void initialize(void * /*userdata*/, GDExtensionInitializationLevel level) {
  if (level != GDEXTENSION_INITIALIZATION_SCENE) {
    return;
  }
  g_identity_load_ns = rs::warm_now_ns();
  g_api_main = std::this_thread::get_id();
  g_api = std::make_unique<cap::Api>(g_api_main);
  apply_low_processor_sleep();
  g_state.calibration_path = env_string("GRC_CALIBRATION");
  g_state.abi_table_path = env_string("GRC_ABI_TABLE");
  g_state.calibration_source = g_state.calibration_path.empty() && !g_state.abi_table_path.empty()
                                   ? "derived" : "record";
  g_state.evidence_dir = env_string("GRC_EVIDENCE_DIR");
  const std::string mode = env_string("GRC_MODE");
  g_state.mode = mode.empty() ? std::string("validate") : mode;
  const std::string rigid3d = env_string("GRC_RIGID3D");
  g_rearm.rigid3d = rigid3d_version(rigid3d);
  const std::string canvas2d = env_string("GRC_CANVAS2D");
  g_rearm.canvas2d = canvas2d == "3" ? 3 : canvas2d == "2" ? 2 : canvas2d == "1" ? 1 : 0;
  bool project_globals = false;
  const bool globals_valid =
      rs::parse_globals_statement(env_string("GRC_GLOBALS"), &project_globals);
  g_rearm.project_globals = project_globals && g_rearm.canvas2d;
  const std::string frames = env_string("GRC_DISARM_AFTER_FRAMES");
  g_state.disarm_after_frames = frames.empty() ? -1 : std::strtoll(frames.c_str(), nullptr, 10);
  const std::string arm_frames = env_string("GRC_ARM_DEFER_FRAMES");  // LATE-SPINE
  g_state.defer_arm_frames = arm_frames.empty() ? 0 : static_cast<std::uint64_t>(
                                                          std::strtoull(arm_frames.c_str(), nullptr, 10));
  g_stream.path = env_string("GRC_STREAM_OUT");
  g_stream.patch_path = env_string("GRC_STREAM_PATCH_OUT");
  g_live.listen = env_string("GRC_LIVE_LISTEN");
  // LS3: the per-load paths each arm derives its own from, and the re-arm test knobs.
  g_rearm.evidence_root = g_state.evidence_dir;
  g_rearm.stream_out = g_stream.path;
  g_rearm.patch_out = g_stream.patch_path;
#if SCENEWIRE_DEV_PATHS
  g_rearm.fault = env_string("GRC_REARM_FAULT");
  if (!g_rearm.fault.empty()) {
    static const char *kFaults[] = {"keep-served", "keep-listener", "keep-hub", "skip-mirror-reset",
                                    "skip-inflight-wait", "skip-root-restore", "standby-view-off"};
    if (std::none_of(std::begin(kFaults), std::end(kFaults),
                     [](const char *k) { return g_rearm.fault == k; })) {
      log_line("init: ignoring an unknown GRC_REARM_FAULT=" + g_rearm.fault);
      g_rearm.fault.clear();
    } else {
      log_line("init: sabotage GRC_REARM_FAULT=" + g_rearm.fault);
    }
  }
  g_rearm.trim = env_string("GRC_TEST_TRIM_AT_DISARM") == "1";
  {
    uint64_t delay = 0;
    if (env_non_negative("GRC_TEST_INFLIGHT_DELAY_MS", 0, &delay) && delay > 0 && delay <= 10000) {
      hooks_set_test_inflight_delay_ms(static_cast<uint32_t>(delay),
          env_string("GRC_TEST_INFLIGHT_SITE") == "materialize",
          env_string("GRC_TEST_INFLIGHT_SITE") == "admission");
      log_line("init: test inflight delay " + std::to_string(delay) + " ms (off-main texture creates)");
    }
  }
#endif
  swap_cycle_configure();
#if SCENEWIRE_DEV_PATHS
  // GRC_VALIDATION_LOG=on|off, per load, default off. The
  // validation logs (hooks.cpp log_entry and its callers' pre-copies, the direct g_mutex sites and
  // read_image) feed counters.json `captured` and cost about 80 us a frame on capture-scale;
  // validation runners set `on` and assert counters.json `validation_log`.
  {
    const std::string validation_log = env_string("GRC_VALIDATION_LOG");
    if (validation_log.empty() || validation_log == "off") {
      hooks_set_validation_log(false);
    } else if (validation_log == "on") {
      hooks_set_validation_log(true);
    } else {
      g_state.validation_log_error =
          "invalid GRC_VALIDATION_LOG=" + validation_log + " (expected on or off)";
      log_line("init: " + g_state.validation_log_error);
    }
    // Test-only sabotage (validation-log-ignored): the knob is read and reported, the logs still run.
    if (env_string("GRC_VALIDATION_LOG_SABOTAGE") == "ignored") {
      hooks_set_validation_log(true);
      log_line("init: sabotage validation-log-ignored (the logs run whatever the knob says)");
    }
  }
#endif
  hooks_set_main_thread();
  // CAR6: consumer carriers (rs_carrier_ext.h) and the RenderStreamCarrier class (rs_carrier_gd.h)
  // for engine-language consumers; neither changes anything until a consumer uses it.
  live::carrier_registry().set_log([](const std::string &line) { log_line(line); });
  {
    std::string why;
    if (!live::gd_carrier_class_register(&why)) {
      log_line("carrier class: " + why);
    }
    if (!cap::gd_capture_register(api_invoke, g_state.mode == "standby" || g_state.mode == "arm" || g_state.mode == "detached", &why,
        [](const std::string &method, const rs::tweens::Value &value) {
          const auto now = rs::tweens::ticks_usec();
          if (method == "tween_begin") g_live.hub->tweens().begin(value,now,rs::tweens::resolve_node,rs::tweens::resolve_material);
          else g_live.hub->tweens().cancel(value,now);
        }, []() {
          return std::this_thread::get_id() == g_api_main && g_state.armed && g_live.hub &&
                 g_live.hub->tweens().on();
        }, [](const std::optional<rs::flipbooks::Request> &request) {
          auto &books = g_live.hub->flipbooks();
          if (!request) {
            books.retire_idle(rs::flipbooks::resolve_target, rs::flipbooks::source_alive);
            books.reject_begin("invalid-record");
          } else {
            books.begin(*request, rs::tweens::ticks_usec(), rs::flipbooks::resolve_target,
                        rs::flipbooks::resolve_source, rs::flipbooks::source_alive);
          }
        }, [](std::optional<std::int64_t> id) {
          g_live.hub->flipbooks().cancel(id, rs::flipbooks::resolve_target, rs::flipbooks::source_alive);
        }, []() {
          return std::this_thread::get_id() == g_api_main && g_state.armed && g_live.hub;
        }, g_rearm.rigid3d ? api_rigid3d : nullptr, g_rearm.rigid3d)) {
      log_line("capture class: " + why);
    }
    if (g_iface.object_callbacks) {
      void *target = cap::gd_capture_object_callbacks(rs::adopt_node_added, on_shutdown,
                                                     on_process_frame, rs::predraw_pump_seen);
      scene_callback_target = target;
      rs::adopt_set_callback_target(target);
      void *loop = nullptr, *root = nullptr;
      ObjectCallable exiting(target, "_rs_tree_exiting");
      const auto connect = method_bind("Object", "connect", 1469446357LL);
      std::int64_t result = -1;
      if (exiting.ptr() && connect &&
          call_object_getter(method_bind("Engine", "get_main_loop", 1016888095LL),
                             singleton_object("Engine"), &loop) &&
          call_object_getter(method_bind("SceneTree", "get_root", 1757182445LL),
                             cast_to(loop, "SceneTree"), &root) && root) {
        StringName signal("tree_exiting");
        const std::int64_t flags = 0;
        const void *args[] = {signal.ptr(), exiting.ptr(), &flags};
        g_iface.object_method_bind_ptrcall(connect, root, args, &result);
      }
      root_exit_connected = result == 0;
      if (!root_exit_connected || !attachment_callbacks(g_state.mode != "detached")) {
        refuse("frame-callback-unavailable");
        return;
      }
    }
    // RenderStreamTrack, a script receiver of one track kind.
    if (!live::gd_track_class_register(&why)) {
      log_line("track class: " + why);
    }
  }
  if (!g_state.evidence_dir.empty()) {
    g_state.evidence_ready = make_directories(g_state.evidence_dir);
    if (!g_state.evidence_ready) {
      log_line("cannot create evidence directory " + g_state.evidence_dir);
    }
  }
  log_line("scene init: mode=" + g_state.mode + " calibration=" +
           (g_state.calibration_path.empty() ? "<unset>" : g_state.calibration_path) +
           " evidence=" + (g_state.evidence_dir.empty() ? "<stdout>" : g_state.evidence_dir) +
           " disarm_after_frames=" + std::to_string(g_state.disarm_after_frames) +
           " arm_defer_frames=" + std::to_string(g_state.defer_arm_frames) +
           " stream=" + (g_stream.path.empty() ? std::string("<off>") : g_stream.path) +
           " live=" + (g_live.listen.empty() ? std::string("<off>") : g_live.listen));
  if (!rigid3d.empty() && !g_rearm.rigid3d) {
    g_rearm.rigid3d_config_error = "invalid GRC_RIGID3D (expected 1, 3 or 4)";
  }
  const std::string rigid3d_missing = env_string("GRC_RIGID3D_MISSING");
  g_rearm.rigid3d_missing_solid = rigid3d_missing == "solid";
  if (const char *why = rigid3d_missing_refusal(g_rearm.rigid3d, rigid3d_missing);
      why && !g_rearm.rigid3d_config_error) {
    g_rearm.rigid3d_config_error = why;
  }
  // The stream settings of versions 3 and 4 are checked here, per load, before any stream or picture exists.
  // stream_start reads them again at every arm and applies the same rule.
  if (rigid3d_named_world(g_rearm.rigid3d)) {
    uint64_t inline_max = 0;
    const bool inline_off =
        env_non_negative("GRC_RESOURCE_INLINE_MAX_BYTES", 0, &inline_max) && inline_max == 0;
    // GRC_TEXTURE_PENDING is not judged here: an arm may set it, and stream_start reads it.
    if (const char *why = rigid3d_settings_refusal(g_rearm.rigid3d, env_string("GRC_LIVE_AUTH"),
                                                   inline_off, false)) {
      g_rearm.rigid3d_config_error = why;
    }
  }
#if SCENEWIRE_DEV_PATHS
  if (const char *delay = GRC_TEST_SWITCH("GRC_RIGID3D_DELAY_FRAMES");
      !g_rearm.rigid3d_config_error && delay && *delay) {
    const char *end = delay + std::strlen(delay);
    const auto result = std::from_chars(delay, end, g_rearm.rigid3d_delay_frames);
    if (!g_rearm.rigid3d || result.ec != std::errc{} || result.ptr != end) {
      g_rearm.rigid3d_config_error =
          "GRC_RIGID3D_DELAY_FRAMES requires GRC_RIGID3D=1 and a nonnegative frame count";
    }
  }
#endif
  if (!canvas2d.empty() && !g_rearm.canvas2d) {
    g_rearm.canvas2d_config_error = "invalid GRC_CANVAS2D (expected 1, 2 or 3)";
  } else if (g_rearm.canvas2d && g_rearm.rigid3d) {
    g_rearm.canvas2d_config_error = "GRC_CANVAS2D cannot be combined with GRC_RIGID3D";
  } else if (g_rearm.canvas2d && !globals_valid) {
    g_rearm.canvas2d_config_error = "invalid GRC_GLOBALS (expected project)";
  }
  if (!check_stream_version()) return;
  if (g_rearm.rigid3d_config_error) {
    refuse(g_rearm.rigid3d_config_error);
    return;
  }
  if (g_rearm.canvas2d_config_error) {
    refuse(g_rearm.canvas2d_config_error);
    return;
  }
  if (g_rearm.rigid3d && g_state.mode == "arm") {
    refuse(g_rearm.rigid3d == 4 ? "rigid3d requires an explicit arm with capture frames"
                                : "rigid3d requires an explicit parametersOnly arm with capture frames");
    return;
  }
  audio::initialize(g_state.evidence_dir);
  attempt("scene-init");
}

}  // namespace

}  // namespace grc

extern "C" GRC_EXPORT GDExtensionBool
grc_library_init(GDExtensionInterfaceGetProcAddress p_get_proc_address,
                 GDExtensionClassLibraryPtr p_library,
                 GDExtensionInitialization *r_initialization) {
  if (r_initialization == nullptr) {
    return 0;
  }
  r_initialization->minimum_initialization_level = GDEXTENSION_INITIALIZATION_SCENE;
  r_initialization->userdata = nullptr;
  r_initialization->initialize = grc::initialize;
  r_initialization->deinitialize = grc::deinitialize;

  if (!grc::iface_load(p_get_proc_address, p_library)) {
    grc::log_line("GDExtension interface incomplete: missing " + grc::g_iface.missing);
    return 1;  // loaded, but every later decision refuses
  }
  if (!grc::g_iface.register_main_loop_callbacks) {
    grc::entry_impl::g_frame_registered = false;
    return 1;
  }
  GDExtensionMainLoopCallbacks callbacks = {};
  callbacks.startup_func = grc::on_startup;
  callbacks.shutdown_func = grc::on_shutdown;
  callbacks.frame_func = grc::on_frame;
  grc::g_iface.register_main_loop_callbacks(p_library, &callbacks);
  return 1;
}
