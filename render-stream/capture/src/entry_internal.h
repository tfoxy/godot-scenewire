#pragma once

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
#include "rs_once_hold.h"
#include "rs_project_globals.h"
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

#pragma GCC visibility push(hidden)

namespace grc {
namespace entry_impl {

struct State {
  // Configuration, read once at SCENE initialisation.
  std::string calibration_path;
  std::string abi_table_path;
  std::string calibration_source = "record";
  std::string derived_record, derive_error;
  std::string evidence_dir;
  std::string mode = "validate";
  int64_t disarm_after_frames = -1;
  // LATE-SPINE: GRC_ARM_DEFER_FRAMES=N defers the arm (snapshot/adoption/publish) until the
  // capture has seen N frame callbacks, while the hooks stay installed from extension load. This
  // lets a capture armed late still observe pre-arm resource creation (canvas_texture_create /
  // set_channel, ...), which the adoption path then resolves. 0 (default): arm at load.
  uint64_t defer_arm_frames = 0;
  // LS0: the deferred arm's wait is logged once, not once a frame (an fprintf, an fflush and a
  // write a frame, about 15 us on a standby seat).
  bool defer_logged = false;
#if SCENEWIRE_DEV_PATHS
  // LS0: GRC_VALIDATION_LOG, read once at SCENE initialisation. A value that is neither `on` nor
  // `off` refuses at the first attempt, before the vtable is patched.
  std::string validation_log_error;
#endif
  bool evidence_ready = false;
  // GRC_MODE=standby published the standby table and waits (until
  // LS2's arm()); every arm passes through standby first. GRC_STANDBY_FAULT is the test-only
  // sabotage of the standby table (rs_standby.h).
  bool standby = false;
  bool preserve_lean = false;
  bool api_pending_arm = false;
  rs::StandbyFault standby_fault = rs::StandbyFault::None;

  bool identity_pending = false, fingerprint_async = false;
  std::string fingerprint_error;
  uint64_t identity_start_frame = 0, identity_wait_frames = 0;
  uint64_t requests_queued_on_identity = 0;
  double identity_ready_ms = 0;
  bool identity_checked = false;
  std::size_t identity_check_count = 0;
  uint64_t fingerprint_hash_count = 0, fingerprint_ns = 0;
  Calibration calib;
  ProcessFingerprint fp;
  LiveVtableFacts facts;
  std::vector<CheckResult> checks;
  ShadowVtable shadow;

  bool decided = false;
  bool shader_clock_logged = false;  // P3-TM: the clock's unavailability is logged once
  bool armed = false;
  bool vptr_written = false;
  // LATE-SPINE: the vtable is patched (hooks installed) before the arm, so resource creation is
  // observed during a deferred arm's pre-arm frames; the arm itself (adoption/snapshot/publish)
  // is what GRC_ARM_DEFER_FRAMES defers.
  bool hooks_patched = false;
  // LS0: the vtable was restored at shutdown or deinitialize although the capture never armed.
  std::string unarmed_restore_phase;
  bool unarmed_restore_restored = false;
  // LS3: a disarm that published the standby table restores the engine's at shutdown.
  std::string standby_restore_phase;
  std::string disarm_table;
  bool disarmed = false;
  bool disarm_was_shadow = false;
  bool disarm_restored = false;
  int64_t disarm_frame = -1;
  std::string status = "error";
  std::string reason = "not-initialized";

  uint64_t frames_total = 0;
  bool draw_pending = false;  // process_frame ran and no draw has returned yet
  // Without a frame callback: whether a draw returned since the last process_frame, and between
  // the two before it. A publish without a draw clears draw_pending too, so these stand apart.
  bool drew = true;
  bool drew_before = true;
  uint64_t frames_armed = 0;

  std::string display_server;
  std::string rendering_driver;
  std::string rendering_method;

  // The hook plan of the arm decision (session capture.hooks_*).
  HookPlan plan;

  // GRC_HEADLESS_CANVAS_TEXTURE as given (empty: unset), the parsed mode, and the shim's state:
  // "off" (not asked for), "armed", or "refused" with `ct_shim_reason`
  // (rs_canvas_texture_shim.h).
  // HSD: unset or `auto` takes the headless default (rs::headless_defaults_apply), and the
  // resolved value lands here; `ct_shim_env_set` is then "reported" (asked for, or defaulted on),
  // `headless_defaults` whether the defaults applied to this host and stream.
  std::string ct_shim_env;
  bool ct_shim_env_set = false;
  bool ct_shim_defaulted = false;
  bool headless_defaults = false;
  rs::CanvasTextureShimMode ct_shim_mode = rs::CanvasTextureShimMode::Off;
  std::string ct_shim_state = "off";
  std::string ct_shim_reason;

  // HTR (rs_texture_release.h): GRC_HEADLESS_TEXTURE_RELEASE as given (`htr_env_set`: the variable
  // is set, so result.json and evidence/headless-texture-release.json report it), the decision
  // ("off", "active", "ignored" with `htr_reason`, or "refused" for an invalid value) and the
  // GRC_HEADLESS_TEXTURE_RELEASE_FAULT knob.
  std::string htr_env;
  bool htr_env_set = false;
  rs::TextureReleaseMode htr_mode = rs::TextureReleaseMode::Off;
  rs::TextureReleaseFault htr_fault = rs::TextureReleaseFault::None;
  std::string htr_state = "off";
  std::string htr_reason;

  std::string evict_state = "off", evict_reason;

  std::uint64_t evict_last_write = 0;
  bool evict_written = false;

  bool hold_configured = false;
  std::string hold_state, hold_reason, hold_fault;
  bool hold_written = false;
  std::uint64_t hold_last_write = 0, hold_written_gen = 0;

  // PM5: GRC_HEADLESS_PARTICLES and
  // GRC_PREDRAW_PUMP as given, parsed, and the pump's counters.
  std::string pt_shim_env;
  std::string pump_env;
  rs::ParticlesShimMode pt_shim_mode = rs::ParticlesShimMode::Off;
  bool pump = false;
  bool pump_connected = false;
  uint64_t pump_fired = 0;
  uint64_t pump_skipped = 0;
};

// Main-thread registration. Only the immutable world is shared with formation.
struct Rigid3dRegistration {
  std::shared_ptr<const rs::rigid3d::WorldBlock> world;
  rs::rigid3d::scene::Resources resources;  // version 4's registered meshes and textures
  uint64_t generation = 0;
  uint64_t version = 0;
  bool sampling = false;
#if SCENEWIRE_DEV_PATHS
  std::unique_ptr<rs::HeldSnapshot> delayed;
  uint64_t delay_start = 0;
#endif
};

// The render-stream/24 file publication. `status` is result.json
// `stream.status`: off | open | closed | refused | open-failed.
struct Stream {
  Rigid3dRegistration rigid3d;
  uint64_t arm_t0_ns = 0;
  uint64_t adopt_frame_budget_us = 4000;
  std::string path;        // GRC_STREAM_OUT (full sink); empty when unset
  std::string patch_path;  // GRC_STREAM_PATCH_OUT (patch sink); empty when unset
  std::string status = "off";
  std::string reason;  // empty -> null
  // GRC_UNKNOWN_ITEM, read at arm.
  rs2::UnknownItemPolicy unknown_item_policy = rs2::UnknownItemPolicy::Strict;
  // GRC_SHADER_POLICY, read at arm (source | params | parametersOnly | exclude).
  rs2::ShaderPolicy shader_policy = rs2::ShaderPolicy::Source;
  // canvas2d, read when the stream opens: the session grant and the engine's own
  // get_default_clear_color slot.
  std::optional<rs2::Canvas2dInfo> canvas2d;
  void *clear_color_getter = nullptr;
  bool root_nonfinite_logged = false;
  rs::stills::Registry static_textures;
  rs::OnceHold once_hold;
  uint64_t once_held_bytes = 0;
  // Adoption, texture decoding and float formats are selected at arm.
  rs::Gate8Policy gate8;
  // GRC_MESH_DYNAMIC*, read at arm.
  rs2::MeshDynamicPolicy mesh_dynamic;
  rs::AdoptStats adopt_stats;
  // G8r: GRC_ADOPT_FAULT (lazy resource adoption's fault knob), read at arm.
  rs::AdoptFault adopt_fault = rs::AdoptFault::None;
  // GRC_TEXTURE_WORKERS and its knobs, read at arm,
  // and the publication hold-back that waits for the workers' hashes (unused when sync).
  rs::TextureWorkerConfig workers;
  rs::RestConfig rest;  // TDR: the at-rest coding (rs_payload_rest.h)
  rs::HoldBack holdback;
  bool workers_started = false;
  uint64_t texture_cache_max_bytes = 0;  // G8kc: GRC_TEXTURE_CACHE_MAX_BYTES (0: unbounded)
#if SCENEWIRE_DEV_PATHS
  std::optional<rs::CacheStats> final_texture_cache_stats;
#endif
  // G8ku: the /9 basis-uastc encode pool (rs_texture_basis.h) and its knobs.
  bool basis = false;
  bool encoders_started = false;
  rs::BasisConfig basis_config;
  std::vector<std::int64_t> basis_prepare_rids;  // outstanding main-thread prepare requests
  // G8a (D13): GRC_MIRROR_MAX_ITEMS / GRC_MIRROR_MAX_COMMANDS, read at arm.
  size_t max_items = rs2::kMaxLiveItems;
  size_t max_commands = rs2::kMaxCommandsPerItem;
  // P3-CAP: the file sinks' and the store's I/O thread (rs_file_writer.h); null under
  // GRC_FILE_WRITER=sync. Declared before the sinks and the store it serves, so it is destroyed
  // after them (their close() drains it).
  std::unique_ptr<rs::FileWriter> writer;
  std::unique_ptr<rs2::FileRecordSink> full_sink;
  std::unique_ptr<rs2::FileRecordSink> patch_sink;
  std::unique_ptr<rs2::Publisher> publisher;
  // Gate 2 (G2b2): the resource policy, the store directory (GRC_RESOURCE_STORE_DIR; null when
  // every payload travels inline), the budget and the spurious-texture-update frame (0: off).
  rs2::ResourcePolicy policy;
  std::string store_dir;
  std::unique_ptr<rs::ResourceStore> store;
  uint64_t budget_bytes = 512ull << 20;
  uint64_t retained_bytes_max = 0;
  uint64_t spurious_frame = 0;
#if SCENEWIRE_DEV_PATHS
  bool publish_before_draw = false;
  // Gate 2 (G2a): evidence/resources.jsonl, the texture hook log
  // (rs_resource_log.h), written whenever a stream is enabled.
  std::FILE *resources_file = nullptr;
  std::string resources_path;
  // GRC_HOOK_LOG (G6r, Q3d), read at arm: with `off`, resources.jsonl's file is never opened (no
  // per-call lines reach disk) and the buffered lines are discarded every frame instead of
  // written, so a long run's buffer never grows unbounded. Counters, counters.json and the
  // mirror are unaffected either way: they do not read resources.jsonl.
  bool hook_log_on = true;
#endif
  // GRC_FREEZE_PARTICLES, read at arm. Empty/unset/off/0 = off (the
  // pure stream, byte-identical to today); on/1 marks the seat particle-frozen. It changes nothing
  // on the wire: it is recorded in host evidence (result.json) and gates the two FRZ-P sabotages.
  bool freeze_particles = false;
};

// Admission is shared across carriers, with separate pools for viewers and tracks.
constexpr uint64_t kLiveMaxConnections = 64;
constexpr uint64_t kLiveMaxTracks = 64;

inline std::string invalid_live_max_connections() {
  return "invalid GRC_LIVE_MAX_CONNECTIONS (a decimal integer 1.." +
         std::to_string(kLiveMaxConnections) + ")";
}

// How long the host waits for receivers to close after their end record (rs_live.h, finish).
constexpr uint64_t kLiveLingerNs = 1500ull * 1000ull * 1000ull;

// The live adapter (G1c2). `status` is evidence/live.json and result.json
// `live.status`: off | listening | refused | failed, then closed.
struct Live {
  std::string listen;  // GRC_LIVE_LISTEN as given; empty when unset
  std::string status = "off";
  std::string address;
  int64_t port = -1;
  std::string reason;
  // G2c2: what the server serves over HTTP. Declared before `server`, which holds a pointer to
  // it, so it outlives the server.
  std::unique_ptr<rs::ServedResources> served;
  bool served_flipbook_extras = false;
  std::unique_ptr<audio::AudioResources> audio_resources;
  // wss on `ws`, from the net module, when GRC_LIVE_TLS_CERT/KEY are
  // set. Declared before `carriers`, whose `ws` server holds a pointer to it.
  std::unique_ptr<live::NetTlsContext> tls;
  bool lan_plaintext = false;  // D12: GRC_LIVE_LAN_PLAINTEXT=allow (plaintext from LAN peers too)
  rs2::ServingSummary serving;  // every GET the server answered, for the summary
  // CAR1: the hub's transport; carrier `ws` (index 0) is the rs_ws server, `ws` points at it.
  std::unique_ptr<live::CarrierSet> carriers;
  live::WsCarrier *ws = nullptr;
  // CAR3: carrier `wt` (index 1) when GRC_LIVE_CARRIERS lists it, from the net module.
  bool wt_enabled = false;
  // CAR6: `ws` runs only when GRC_LIVE_CARRIERS lists it (the default list is `ws`).
  bool ws_enabled = true;
  // CAR6 (rs_carrier_ext.h): the consumer carriers registered before the arm, handed over when the
  // registry closed at the arm; the listed ones are moved into the set, the rest destroyed.
  std::vector<live::RegisteredCarrier> registered;
  const grc_net_module_table_v1 *net_module = nullptr;
  std::string wt_listen;  // GRC_LIVE_WT_LISTEN as given ("" = GRC_LIVE_LISTEN's host and port)
  std::string wt_cert = "self";
  std::string wt_congestion;  // GRC_LIVE_WT_CONGESTION as given ("" = cubic); `wt` checks it
  std::string tls_cert;
  std::string tls_key;
  // GRC_LIVE_TLS_CERT_PEM / GRC_LIVE_TLS_KEY_PEM: the pair as text instead of paths. Scrubbed once
  // the carriers have started (scrub_tls_pem); the environment itself is left for a re-arm.
  std::string tls_cert_pem;
  std::string tls_key_pem;
  std::unique_ptr<rs2::Hub> hub;
  std::unique_ptr<rs::TexturePreviewProducer> previews;
  // the track grant and its hub, built only when GRC_LIVE_TRACKS
  // grants a kind (null otherwise: live_drain's one extra null test). Declared after `carriers`,
  // whose set it sends through, so it is destroyed first.
  rs::tracks::TrackConfig track_config;
  uint64_t max_tracks = 0;
  std::unique_ptr<rs::tracks::TrackHub> tracks;
  // After the end records went out: wait (bounded) for the receivers to close first
  // (rs2::Hub::finish).
  bool ending = false;
  bool stopped = false;
  uint64_t linger_ns = kLiveLingerNs;
  bool close_async = false;
  bool closing = false;
  uint64_t linger_deadline_ns = 0;
  // G7n (live.json): GRC_LIVE_ALLOWED_ORIGINS as parsed, GRC_LIVE_CREDIT_WINDOW_MAX, and the
  // listener sabotage (no-cors | accept-any-origin | token-ignored | window-overrun; empty when
  // none).
  std::vector<std::string> allowed_origins;
  // GRC_LIVE_EXPOSE. Recorded in live-carriers.json only.
  live::Expose expose = live::Expose::Loopback;
  uint64_t credit_window_max = rs2::kHostCreditWindow;
  std::string listener_sabotage;
  std::string live_coding = "zstd-base";  // W11t: GRC_LIVE_CODING (what /11 hellos may get)
  // G8kz: GRC_HTTP_ENCODING (default zstd,gzip): the codings the host offers on resource
  // GETs, most preferred first.
  std::vector<live::Coding> http_codings;
  bool http_coding_on = false;
};

// Item identity: GRC_ITEM_META's grant (0:
// nobody gets identities), the file sinks' request (GRC_ITEM_META_FILE*: off unless set), the
// hub's union counter last seen, and the main thread's identity host. The frame callback tests
// `grant` (one branch when off), then `on` (no viewer and no file asked: nothing per item).
struct ItemMetaState {
  bool configured = false;
  bool config_ok = true;
  std::string config_error;
  uint32_t grant = 0;
  uint64_t budget_us = 2000;
  uint64_t sweep = 64;  // ID3: GRC_ITEM_META_SWEEP
  std::string sabotage;
  rs::item_meta::Request file;  // the file sinks' grant (empty: no records in recordings)
  uint64_t hub_version = ~uint64_t{0};
  bool on = false;
#if SCENEWIRE_DEV_PATHS
  std::FILE *log = nullptr;
#endif
  rs::item_meta::Host host;
};

// VS2 (viewport-surfaces-design.md D3, D6, Q3b): GRC_VIEWPORTS and GRC_VIEWPORT_SABOTAGE, read at
// load (before hooks_plan); viewports live = speaks /16 and all twenty `viewport` hooks planned
// (rs_mirror.h set_viewports, rs_adopt.h adopt_set_viewports_live). A bad value refuses the stream
// at arm, like every other GRC_* refusal.
struct ViewportsState {
  rs::ViewportsPolicy policy;
  std::string error;  // a bad GRC_VIEWPORTS / GRC_VIEWPORT_SABOTAGE value (refused at arm)
  bool live = false;  // decided at load (hooks_viewports_live()); the stream's copy below
  bool stream_live = false;  // this stream's: set at arm, cleared at the next arm
  uint64_t node_route_calls = 0;  // resolve_unresolved_proxies calls this stream
  uint64_t node_route_bound = 0;  // their returns, summed
};

// The hint table, the file sinks' hinted set and the evidence. Hints cover payloads a viewer
// can fetch ahead of time, so they are disabled for inline-only delivery.
struct HintState {
  bool on = false;
  // GRC_RESOURCE_HINTS and GRC_RESOURCE_HINT_PATHS, read at arm.
  rs::ResourceHintMode mode = rs::ResourceHintMode::On;
  rs::ResourceHintPaths paths;
  std::vector<bool> integrator_seen;  // indexed by paths.index
  std::vector<std::string> integrator_missing;
  bool integrator_reported = false;
  uint64_t budget = rs::hints::kDefaultBudgetBytes;  // GRC_RESOURCE_HINT_BUDGET_BYTES
  uint64_t inline_max = 0;
  rs::hints::Sabotage sabotage = rs::hints::Sabotage::None;  // GRC_HINT_SABOTAGE (never on the wire)
  rs::hints::Table table;
  rs::hints::Sent file_sent;  // both file sinks write the same records
  rs::hints::Refresh refresh;
  rs::WarmHintCursor warm_cursor;
  rs::PayloadMap in_state;  // the last published state's payloads (set_in_state())
  uint64_t in_state_revision = 0;
  void set_in_state(const rs::PayloadMap &payloads) {
    if (!in_state.same(payloads)) {
      in_state = payloads;
      ++in_state_revision;
    }
  }
#if SCENEWIRE_DEV_PATHS
  std::FILE *log = nullptr;  // GRC_EVIDENCE_DIR/hints.jsonl
#endif
  // result.json gate8.hints
  uint64_t sources_create = 0;
  uint64_t sources_warm = 0;
  uint64_t sources_integrator = 0;
  uint64_t skipped_inline = 0;  // payload_bytes <= inline_max_bytes: never hinted
  uint64_t added = 0;
  uint64_t removed_freed = 0;
  uint64_t removed_changed = 0;
  uint64_t budget_drops = 0;
#if SCENEWIRE_DEV_PATHS
  uint64_t file_hints = 0;
  uint64_t file_unhints = 0;
#endif
  uint64_t store_writes = 0;
  uint64_t store_failures = 0;
  uint64_t table_peak = 0;
  uint64_t admitted_bytes_max = 0;
  uint64_t pinned_max = 0;
};

// LS3 (live-swap-design.md Q3): the per-load facts a re-arm needs, the test-only knobs, and what a
// GRC_REARM_FAULT sabotage keeps alive on purpose. Arm 1 writes where a capture always did; arm
// k >= 2 writes its evidence under GRC_EVIDENCE_DIR/arm-<k>/ and its recordings (and resource
// store) as <path>.arm-<k>, so a re-arm never overwrites what an earlier arm wrote.
struct Rearm {
  int rigid3d = 0;  // GRC_RIGID3D: the version, 1, 3 or 4; 0 is off.
  bool rigid3d_missing_solid = false;  // GRC_RIGID3D_MISSING=solid, with versions 3 and 4
  const char *rigid3d_config_error = nullptr;  // Per load, survives detach and standby rebuilds.
  int canvas2d = 0;                           // GRC_CANVAS2D version
  const char *canvas2d_config_error = nullptr;  // Per load, like rigid3d_config_error.
  bool project_globals = false;                 // GRC_GLOBALS=project, with canvas2d
#if SCENEWIRE_DEV_PATHS
  uint64_t rigid3d_delay_frames = 0;
#endif
  std::string evidence_root;
  std::string stream_out;
  std::string patch_out;
  uint64_t arm_index = 0;  // the arm in progress, or the last one (1-based)
  std::string fault;       // GRC_REARM_FAULT
  bool trim = false;       // GRC_TEST_TRIM_AT_DISARM=1: trim the heap before `disarmed`
  // The root Window's min_size: the value before this arm's write, and the write itself.
  uint64_t window_id = 0;
  bool min_recorded = false;
  bool min_written = false;
  int32_t min_before[2] = {0, 0};
  int32_t min_set[2] = {0, 0};
  std::string min_restore = "none";  // none | restored | changed | unreadable | skipped
  // Kept alive by a sabotage (never in a product run); released at shutdown.
  std::vector<std::unique_ptr<rs::ServedResources>> kept_served;
  std::vector<std::unique_ptr<live::NetTlsContext>> kept_tls;
  std::vector<std::unique_ptr<live::CarrierSet>> kept_carriers;
  std::vector<std::unique_ptr<rs2::Hub>> kept_hubs;

  bool release_recorded = false;
};

// GRC_SWAP_CYCLE=<armed>:<idle>:<n>[:control] (test only, D2): n cycles of an arm, <armed> armed
// frames, a disarm and <idle> idle frames, driven through the same RenderStreamCapture calls a
// consumer makes. A standby capture starts with an idle phase (phase 0, the pure-standby baseline).
// `control` never arms but samples at the same frames, for a paired standby-only run.
struct SwapCycle {
  bool on = false;
  bool control = false;
  uint64_t armed = 0;
  uint64_t idle = 0;
  uint64_t cycles = 0;
  uint64_t done = 0;           // disarms completed
  uint64_t phase_frame = 0;    // frames_total when the current phase began
  bool idle_phase = true;
  bool requested = false;      // an arm or disarm was asked for and has not landed yet
#if SCENEWIRE_DEV_PATHS
  int64_t phase_cpu_mark = -1;  // opaque main-thread CPU counter at the phase start
  uint64_t phase_callback_ns = 0;
  uint64_t phase_callbacks = 0;
#endif
};

#if SCENEWIRE_DEV_PATHS
// Perf instrumentation: evidence/perf.json
// (render-stream-capture-perf/1, written at disarm and shutdown) and evidence/perf-timeline.jsonl
// (one line per second). Scoped to what capture/src/rs_live.cpp and entry.cpp can measure without
// touching any other file (store_write_us, texture/mesh/shader copy_us and hash_us, param_decode_us
// and the I/O thread's own CPU time would need rs_resource_store.cpp, rs_texture_payload.cpp,
// rs_mesh_payload.cpp, rs_shader_payload.cpp, rs_variant.cpp or rs_ws.cpp, all out of scope for
// this increment; they are declared, not silently missing, in perf.json's `unavailable_stages`).
struct Perf {
  uint64_t arm_ns = 0;
  uint64_t last_frame_ns = 0;  // for frame_interval_us; 0 before the first armed frame
  Histogram frame_interval_us;
  Histogram frame_callback_us;
  Histogram snapshot_us;
  rs::ThreadCpuClock main_thread_clock;
  std::FILE *timeline_file = nullptr;
  std::string timeline_path;
  int64_t timeline_last_second = -1;  // the last whole second a timeline line was written for
  // GRC_PERF_TIMELINE_MAX_BYTES: 0 (unset) = unbounded, the gate default. Otherwise the timeline
  // rotates: perf-timeline.jsonl holds at most max/2 bytes, and when it fills it becomes
  // perf-timeline.jsonl.1 (replacing the previous one), so the pair stays near max (a file overshoots its half by at most one line).
  uint64_t timeline_max_bytes = 0;
  uint64_t timeline_bytes = 0;
};
#endif

// GRC_ROOT_SIZE, read at arm.
using rs2::RootSizePolicy;

struct PresentationRequest {
  std::array<std::int32_t, 2> size;
  std::uint64_t capture_frame;
  std::int64_t process_frame;
};

struct PresentationState {
  RootSizePolicy policy = RootSizePolicy::Observe;
  std::array<std::int32_t, 2> size{};
  std::optional<PresentationRequest> pending;
};

namespace cap = rs::capture;

struct ApiArmInfo {
  bool capture_frames = false;
  std::string session_id, token, root_size;
  int stream_version = 0;
  uint64_t frame = 0;
  double ms = 0;
  uint64_t published = 0;
};

// LS3: the disarm's steps, advanced once a frame callback (api_teardown_advance).
enum class TeardownStep { Idle, Workers, Encoders, Finish, Sinks, Linger, Release };

struct ApiTeardown {
  // The threads only join (or drain a queue they own): the texture pool, then the encode pool, on
  // `pool`; the file sinks' end records, the store's index and the writer on `sinks`; ws/wt on
  // `carriers`. The hub, consumer carriers, signals and gd queues stay on the main thread.
  cap::TeardownThread pool, sinks, carriers;
  TeardownStep step = TeardownStep::Idle;
  bool active = false;
  bool pool_pending = false;
  bool encoders_pending = false;
  std::size_t encoders_dropped = 0;
  bool sinks_pending = false;
  bool carrier_pending = false;
  bool evidence_done = false;
  uint64_t inflight_wait_start_ns = 0, inflight_wait_frames = 0;
  int inflight_max = 0;
  bool inflight_wait_timeout = false;
#if SCENEWIRE_DEV_PATHS
  uint64_t first_frame = 0, last_frame = 0, callbacks = 0, max_callback_us = 0;
  struct Callback { uint64_t frame, us; std::string phase; };
  std::vector<Callback> top;
  std::string callback_phase;
#endif
};

struct SiblingPoolState {
  std::mutex m;
  bool open = false;     // a stream is armed with a second coding
  bool started = false;  // the pool's threads run
};

// LS3: the file sinks' end: both end records, the store's index, then the writer drained and its
// thread joined. It touches only the publisher, the sinks, the store and their writer, which
// nothing else uses once the stream is closing, so a disarm runs it on the teardown thread.
struct SinksEnd {
  bool ok = true;
  bool writer_ok = true;
  std::string writer_error;
};

// GRC_LIVE_HOLD_WINDOWS=
// [<step>:]<from>-<to>,... (the receiver's RS_RECEIVER_SHOT_WINDOWS format, a test knob beside
// GRC_LIVE_AWAIT_HELLO_MS) holds the host's whole timeline at each window's last frame `to` until
// every streaming connection has applied (or submitted) a transaction from inside the window.
// Sends happen only in the frame callback, so the hold has two phases: before this frame's publish,
// until each lagging connection has a free credit slot; after it, until each one's newest
// applied or submitted ack names a frame >= `from`. At wider windows the credit phase may
// finish immediately while the viewer still lags: phase 2 must run independently of phase 1.
// A receiver that kept up acked one before `to`,
// so for it the hold is a no-op; a slow one can no longer fold past a window, nor see the host run
// through one with no transaction in it. A `<q>-<q>` window marks the timeline's last frame q
// (the fixture's quit) and holds it until every receiver applied q itself. GRC_LIVE_HOLD_MS caps each phase (default 10000); a cap that runs out
// logs "timed out" and the host goes on as it would have. Off (unset) by default, so a real-time
// host is byte for byte what it was.
// GRC_LIVE_HOLD_RECOVERY_FRAMES=<n> (a stall leg's knob beside it) holds, after the publish, a
// callback whose send ended a pending episode of at least n frames (a receiver stall's recovery)
// until every receiver applied it: a stall can leave several credit slots free at once, so
// without it the next frame's send can arrive before the recovery is applied and fold it away,
// and the post-stall shot shows that later send instead (a stale-coalesce sabotage then looks
// one frame stale, or not stale at all).
struct LiveHold {
  bool checked = false;
  std::vector<std::pair<uint64_t, uint64_t>> windows;  // (from, to)
  uint64_t recovery_frames = 0;
  uint64_t cap_ms = 10000;
};

extern IdentityDigest g_identity_digest;

extern IdentityEvent g_identity_event;

extern uint64_t g_identity_load_ns;

extern Stream g_stream;

extern ItemMetaState g_meta;

extern ViewportsState g_viewports;

extern HintState g_hints;

extern Rearm g_rearm;

extern SwapCycle g_swap;

extern Live g_live;

#if SCENEWIRE_DEV_PATHS
extern Perf g_perf;
#endif

extern PresentationState g_presentation;

extern State g_state;

extern bool g_frame_registered;

extern std::unique_ptr<cap::Api> g_api;

extern std::thread::id g_api_main;

extern std::string g_api_fault;

extern ApiArmInfo g_api_arm;

extern ApiTeardown g_api_teardown;

extern bool g_hc_shadow;

extern std::string g_hc_shadow_budget;

extern SiblingPoolState g_siblings;

extern SinksEnd g_sinks_end;

extern LiveHold g_live_hold;

#if SCENEWIRE_DEV_PATHS
extern uint64_t g_detach_release_us;

extern uint64_t g_detach_release_count;
#endif

bool attempt(const char *phase);

void hints_start();

void hints_finish();

// The sibling pool (defined with the stream's teardown, below).
void siblings_open();
// The jobs that make decoded payloads held as recipes (rs_payload_recipe.h), from a stream's start to
// the stop of its texture workers, before the linger. close also empties the session memo
// (rs_texture_memo.h); idempotent.
void recipes_open(bool allowed);
void recipes_close();
void siblings_close_begin();

bool sibling_submit(std::function<void()> work);

#if SCENEWIRE_DEV_PATHS
void emit_headless_texture_release();

void api_evidence();
#endif

bool env_non_negative(const char *name, uint64_t fallback, uint64_t *out);  // defined below

void arm_release();

bool inflight_ready(bool blocking);

// Environment arms remain inline; API arms arrive at the same frame boundary as deferred arms.
bool attachment_detach();

cap::Value api_invoke(const std::string &method, const cap::Value::Object &options);
int64_t api_rigid3d(cap::Rigid3dCall call, const cap::ReadRigid3d &read);

void on_startup();

void on_shutdown();

void on_frame();
void on_process_frame();
#if SCENEWIRE_DEV_PATHS
void on_before_draw();
#endif
void on_after_draw();
void on_after_sync();
bool scene_frame_callback(bool connect);
extern bool root_exit_connected;  // made at load only; without it nothing stops a late signal

bool is_listener_sabotage(const char *kind);

bool is_predict_sabotage(const std::string &kind);

bool parse_root_size_policy(const char *value, RootSizePolicy *out, int32_t presentation[2]);

std::string env_string(const char *name);

std::string generate_live_token();

#if SCENEWIRE_DEV_PATHS
void emit(const std::string &name, const std::string &text);

void emit_load(const std::string &name, const std::string &text);

void emit_registry();

std::string result_json();

void emit_canvas_texture_shim();
#endif

cap::Value::Object api_arm_info();

void decide(const std::string &status, const std::string &reason);

void refuse(const std::string &reason);

bool check_stream_version();

#if SCENEWIRE_DEV_PATHS
void perf_timeline_tick(uint64_t now_ns);

void perf_finish();

std::string root_geometry_json(RootSizePolicy policy, const rs::RootInfo &before, const rs::RootInfo &after, rs2::HostSizeStatus status, bool enforce_called, bool enforce_ok, const std::string &enforce_detail);

void resources_drain();
#endif

void resources_start(uint64_t root_viewport_rid);

std::string size_text(const int32_t size[2]);

std::string rect_size_text(const rs2::Rect4 &rect);

void stream_drop_sinks();

bool stream_open_sink(const std::string &path, std::unique_ptr<rs2::FileRecordSink> *out);

std::string sabotage_text(const rs2::SabotageConfig &config);

bool env_positive(const char *name, uint64_t fallback, uint64_t *out);

void item_meta_configure();

bool parse_publish_fps(const char *value, uint64_t *period_ns, uint64_t *target_fps);

void live_decided(const std::string &status, const std::string &reason);

#if SCENEWIRE_DEV_PATHS
void emit_live_carriers();

void refresh_live_tracks();
#endif

bool tracks_configure(std::string *why);

bool tracks_write_credentials(const std::string &view_token, std::string *why);

void scrub_tls_pem();

void ext_carriers_drop_unstarted();

void fill_capture_session_viewport(rs2::Session &session, const rs::RootInfo &root, RootSizePolicy policy, const int32_t presentation_size[2], rs2::HostSizeStatus host_status);
// canvas2d: hand the mirror the clear colour, and before each snapshot read it from the engine.
void note_root_clear_color(const rs2::Color4 &color);
void read_root_clear_color();

void rebase_mirror_viewport(const rs::RootInfo &root);

std::string open_canvas2d();
void stream_start();

void live_drain(uint64_t frame);

void live_close_begin();

void live_close_finish();

void live_finish(rs2::EndReason reason, bool blocking);

void workers_finish();

void texture_prepare_emit(std::int64_t rid, rs::BasisResult result);

std::size_t encoders_finish_begin();

void encoders_finish_wait();

void encoders_finish_end(std::size_t dropped);

void encoders_finish();

#if SCENEWIRE_DEV_PATHS
void census_fields(JsonWriter *json, const rs::RestCensus &c);
#endif

bool stream_finish_main(rs2::EndReason reason);

void stream_sinks_end(rs2::EndReason reason);

void stream_finish_after_sinks(rs2::EndReason reason);

void live_hold_config();

void live_hold_phase(uint64_t frame, uint64_t from, bool credit, uint64_t drain_frame);

#if SCENEWIRE_DEV_PATHS
void multimesh_states_log();

void particles_states_log();
#endif

void hints_frame(uint64_t frame);

std::string api_arm_failure();

void arm_now(const char *source);

bool disarm_hooks(const char *phase);

void disarm_evidence();

#if SCENEWIRE_DEV_PATHS
void thread_census(JsonWriter *json);

void accounting_fields(JsonWriter *json);
#endif

void api_teardown_advance(bool blocking);

void api_disarm_point(const char *phase);

#if SCENEWIRE_DEV_PATHS
void swap_cycle_sample(const char *phase);
#endif

bool attachment_detach_free();

void api_flush();

void rearm_kept_release();

void deinitialize(void * /*userdata*/, GDExtensionInitializationLevel level);

// The session distinguishes an explicit opt-out from missing viewport hooks.
inline rs2::ViewportsMode viewports_mode() {
  if (!g_viewports.policy.on) return rs2::ViewportsMode::Off;
  return hooks_viewports_planned() ? rs2::ViewportsMode::On : rs2::ViewportsMode::Unavailable;
}

#if SCENEWIRE_DEV_PATHS
// Process resident set size in bytes, or zero when unreadable.
inline uint64_t read_rss_bytes() { return rs::rss_bytes(); }
#endif

inline void log_line(const std::string &text) {
  std::fprintf(stdout, "[grc] %s\n", text.c_str());
  std::fflush(stdout);
}

inline uint64_t monotonic_ns() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

inline void resources_finish() {
  rs::resource_log().stop();
#if SCENEWIRE_DEV_PATHS
  resources_drain();
  if (g_stream.resources_file != nullptr) {
    std::fclose(g_stream.resources_file);
    g_stream.resources_file = nullptr;
  }
#endif
}

inline bool siblings_started() {
  std::lock_guard<std::mutex> lock(g_siblings.m);
  return g_siblings.started;
}

inline bool attachment_callbacks(bool frame) {
  if (g_iface.object_callbacks) {
    if (frame == g_frame_registered) return true;
    if (!g_root_finalized && !scene_frame_callback(frame)) return false;
    hooks_set_after_draw(frame ? on_after_draw : nullptr);
    hooks_set_after_sync(frame ? on_after_sync : nullptr);
#if SCENEWIRE_DEV_PATHS
    hooks_set_before_draw(frame ? on_before_draw : nullptr);
#endif
    g_frame_registered = frame;
    return true;
  }
  if (!g_iface.register_main_loop_callbacks) return false;
  GDExtensionMainLoopCallbacks callbacks = {};
  callbacks.startup_func = on_startup;
  callbacks.shutdown_func = on_shutdown;
  callbacks.frame_func = frame ? on_frame : nullptr;
  g_iface.register_main_loop_callbacks(g_iface.library, &callbacks);
  g_frame_registered = frame;
  return true;
}


inline bool attachment_detach() {
  return cap::detach_release(attachment_detach_free, [] {
    // Initial lean loading has never attached; leave the host allocator alone.
    // An explicit attach replaces this mode with standby before any arm.
    if (g_state.mode == "detached") return;
#if SCENEWIRE_DEV_PATHS
    const uint64_t start = monotonic_ns();
#endif
    rs::collect_private_heap();
    rs::heap_trim();
#if SCENEWIRE_DEV_PATHS
    g_detach_release_us = (monotonic_ns() - start) / 1000;
    ++g_detach_release_count;
#endif
  });
}

}  // namespace entry_impl

using namespace entry_impl;

}  // namespace grc

#pragma GCC visibility pop
