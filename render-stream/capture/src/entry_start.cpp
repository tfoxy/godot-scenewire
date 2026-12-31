#include "rs_texture_memo.h"
#include "rs_payload_recipe.h"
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

// GRC_HTTP_ENCODING: live::parse_http_codings (rs_ws.h), default `zstd,gzip`. The first entry is
// how texture bodies are held at rest; the second is made per served body on the sibling pool
// (rs_payload_rest.h "Sibling coding"), which is what a plain-http LAN browser (`gzip, deflate`,
// never zstd) is served.
bool parse_http_encoding(const char *text, std::vector<live::Coding> *out, std::string *error) {
  return live::parse_http_codings(text, out, error);
}

// the largest inline threshold a live host accepts.
constexpr uint64_t kLiveInlineMaxBytes = 1048576;

// GRC_SHADER_POLICY, read at arm: unset or empty is `source`.
bool parse_shader_policy(const char *value, rs2::ShaderPolicy *out) {
  if (value == nullptr || std::strcmp(value, "") == 0 || std::strcmp(value, "source") == 0) {
    *out = rs2::ShaderPolicy::Source;
    return true;
  }
  if (std::strcmp(value, "parametersOnly") == 0) {
    *out = rs2::ShaderPolicy::ParametersOnly;
    return true;
  }
  if (std::strcmp(value, "params") == 0) {
    *out = rs2::ShaderPolicy::Params;
    return true;
  }
  if (std::strcmp(value, "exclude") == 0) {
    *out = rs2::ShaderPolicy::Exclude;
    return true;
  }
  return false;
}

// GRC_UNKNOWN_ITEM, read at arm.
bool parse_unknown_item_policy(const char *value, rs2::UnknownItemPolicy *out) {
  if (value == nullptr || std::strcmp(value, "") == 0 || std::strcmp(value, "strict") == 0) {
    *out = rs2::UnknownItemPolicy::Strict;
    return true;
  }
  if (std::strcmp(value, "skip") == 0) {
    *out = rs2::UnknownItemPolicy::Skip;
    return true;
  }
  return false;
}

// GRC_FREEZE_PARTICLES, read at arm. off/0/empty (default) = off;
// on/1 = the seat is particle-frozen. Any other value refuses.
bool parse_freeze_particles(const char *value, bool *out) {
  if (value == nullptr || std::strcmp(value, "") == 0 || std::strcmp(value, "off") == 0 ||
      std::strcmp(value, "0") == 0) {
    *out = false;
    return true;
  }
  if (std::strcmp(value, "on") == 0 || std::strcmp(value, "1") == 0) {
    *out = true;
    return true;
  }
  return false;
}

// GRC_LIVE_LISTEN: "127.0.0.1:<port>" or "[::1]:<port>"; with
// GRC_LIVE_EXPOSE=lan also "0.0.0.0", "::" or a host IP literal.
// Returns false with *reason "non-loopback" for any other host, or a description of the
// malformation. The rule itself is rs_expose.cpp's, shared with rs_live_host.
bool parse_listen(const std::string &text, live::Expose expose, const char *var, std::string *host,
                  uint16_t *port, std::string *reason) {
  return live::parse_listen_address(text, expose, var, host, port, reason);
}

// GRC_LIVE_CARRIERS, default `ws`; `wt` loads
// the net module and reads GRC_LIVE_WT_LISTEN, GRC_LIVE_WT_CERT and GRC_LIVE_TLS_CERT/KEY (and,
// for ws, GRC_LIVE_LAN_PLAINTEXT); any other name must be a consumer carrier registered before
// the arm (g_live.registered), else it is `carrier-unregistered`; *why is the refusal. `ws` starts
// only when listed (CAR6).
bool live_carriers_ok(std::string *why) {
  std::vector<std::string> names;
  if (!live::parse_carrier_list(grc::rs::env("GRC_LIVE_CARRIERS"), &names, why)) {
    return false;
  }
  g_live.wt_enabled = false;
  g_live.ws_enabled = false;
  for (const std::string &name : names) {
    if (name == "ws") {
      g_live.ws_enabled = true;
      continue;
    }
    if (name == "wt") {
      g_live.wt_enabled = true;
      continue;
    }
    // CAR6: a consumer carrier registered before the arm (rs_carrier_ext.h).
    bool registered = false;
    for (const live::RegisteredCarrier &r : g_live.registered) registered |= r.name == name;
    if (registered) {
      continue;
    }
    *why = "carrier-unregistered: GRC_LIVE_CARRIERS lists " + name +
           ", which is neither built in nor registered before the capture armed";
    return false;
  }
  // D11: the consumer's pair, both or neither, as PEM file paths or as PEM text (never both). It
  // makes `ws` serve wss too (CAR4, D12) and, with GRC_LIVE_WT_CERT=tls, is `wt`'s certificate.
  // Refusals name the variables only, never their values.
  g_live.tls_cert = env_string("GRC_LIVE_TLS_CERT");
  g_live.tls_key = env_string("GRC_LIVE_TLS_KEY");
  g_live.tls_cert_pem = env_string("GRC_LIVE_TLS_CERT_PEM");
  g_live.tls_key_pem = env_string("GRC_LIVE_TLS_KEY_PEM");
  const bool tls_paths = !g_live.tls_cert.empty() || !g_live.tls_key.empty();
  const bool tls_text = !g_live.tls_cert_pem.empty() || !g_live.tls_key_pem.empty();
  if (tls_paths && tls_text) {
    scrub_tls_pem();
    *why = "tls-config-invalid: GRC_LIVE_TLS_CERT/KEY and GRC_LIVE_TLS_CERT_PEM/KEY_PEM are exclusive";
    return false;
  }
  if (g_live.tls_cert.empty() != g_live.tls_key.empty()) {
    *why = "tls-config-invalid: GRC_LIVE_TLS_CERT and GRC_LIVE_TLS_KEY go together";
    return false;
  }
  if (g_live.tls_cert_pem.empty() != g_live.tls_key_pem.empty()) {
    scrub_tls_pem();
    *why = "tls-config-invalid: GRC_LIVE_TLS_CERT_PEM and GRC_LIVE_TLS_KEY_PEM go together";
    return false;
  }
  // D12: whether `ws` also serves plaintext to LAN peers beside wss (rs_expose.h).
  if (!live::parse_lan_plaintext(grc::rs::env("GRC_LIVE_LAN_PLAINTEXT"), g_live.expose,
                                 &g_live.lan_plaintext, why)) {
    return false;
  }
  const std::string wt_cert = env_string("GRC_LIVE_WT_CERT");
  g_live.wt_cert = wt_cert.empty() ? "self" : wt_cert;
  if (g_live.wt_cert != "self" && g_live.wt_cert != "tls") {
    *why = "tls-config-invalid: GRC_LIVE_WT_CERT must be self or tls (got " + wt_cert + ")";
    return false;
  }
  if (g_live.wt_cert == "tls" && !tls_paths && !tls_text) {
    *why = "tls-config-invalid: GRC_LIVE_WT_CERT=tls needs GRC_LIVE_TLS_CERT and GRC_LIVE_TLS_KEY "
           "(or GRC_LIVE_TLS_CERT_PEM and GRC_LIVE_TLS_KEY_PEM)";
    return false;
  }
  if (tls_paths || tls_text) {
    // D8, D12: a pair loads the net module even without `wt`; its TLS session serves wss on ws.
    const grc_net_tls_table_v1 *tls = live::load_net_tls(grc::rs::env("GRC_LIVE_NET_MODULE"), why);
    if (tls == nullptr) {
      scrub_tls_pem();
      return false;
    }
    g_live.tls = tls_text ? live::NetTlsContext::create_pem(tls, g_live.tls_cert_pem, g_live.tls_key_pem, why)
                          : live::NetTlsContext::create(tls, g_live.tls_cert, g_live.tls_key, why);
    if (g_live.tls == nullptr) {
      scrub_tls_pem();
      return false;
    }
  }
  if (!g_live.wt_enabled) {
    return true;
  }
  // D9: same syntax and loopback rule as GRC_LIVE_LISTEN.
  g_live.wt_listen = env_string("GRC_LIVE_WT_LISTEN");
  if (!g_live.wt_listen.empty()) {
    std::string host;
    uint16_t port = 0;
    std::string reason;
    if (!parse_listen(g_live.wt_listen, g_live.expose, "GRC_LIVE_WT_LISTEN", &host, &port, &reason)) {
      *why = reason == "non-loopback"
                 ? std::string("non-loopback")
                 : "wt-listen-invalid: GRC_LIVE_WT_LISTEN=" + g_live.wt_listen + " (" + reason + ")";
      return false;
    }
  }
  // Checked when `wt` starts (NetWtCarrier::start), so a wrong value fails that carrier alone.
  g_live.wt_congestion = env_string("GRC_LIVE_WT_CONGESTION");
  // D8: loaded only now that `wt` is listed; never unloaded.
  g_live.net_module = live::load_net_module(grc::rs::env("GRC_LIVE_NET_MODULE"), why);
  return g_live.net_module != nullptr;
}

// LS3: the root Window's min_size before this arm writes it (GRC_ROOT_SIZE=enforce-min-size or
// presentation:), and the value it writes, so the disarm can put it back.
void rearm_record_min_size(void *window, const int32_t set[2]) {
  if (g_root_finalized) return;
  g_rearm.window_id = window != nullptr && g_iface.object_get_instance_id != nullptr
                          ? g_iface.object_get_instance_id(window) : 0;
  g_rearm.min_recorded = rs::root_get_min_size(window, g_rearm.min_before);
  g_rearm.min_written = true;
  g_rearm.min_set[0] = set[0];
  g_rearm.min_set[1] = set[1];
}

}  // namespace

namespace entry_impl {

// Zeroes and drops this arm's copies of the PEM text. The environment is left alone: a re-arm
// reads it again. Idempotent; stream_start runs it on every exit, arm_release again.
void scrub_tls_pem() {
  for (std::string *s : {&g_live.tls_cert_pem, &g_live.tls_key_pem}) {
    volatile char *p = s->data();
    for (std::size_t i = 0; i < s->size(); ++i) p[i] = '\0';
    s->clear();
    s->shrink_to_fit();
  }
}

// canvas2d: what the stream needs before it opens. Returns the refusal reason, empty when ready.
std::string open_canvas2d() {
  if (!hooks_canvas2d_planned()) {
    if (g_rearm.canvas2d >= 3) {
      const std::string why = hooks_canvas2d_refusal(false, true);
      if (!why.empty()) return why;
    }
    return "canvas2d-hooks-unavailable";
  }
  if (g_rearm.canvas2d >= 2 && g_state.display_server == "headless" && !g_state.pump_connected)
    return "canvas2d-predraw-pump-not-connected";
  const int64_t slot = g_state.calib.slot("get_default_clear_color");
  auto *const table = reinterpret_cast<void **>(g_state.facts.expected_vptr);
  if (slot < 0 || table == nullptr || g_state.facts.singleton == nullptr) {
    return "canvas2d-clear-color-unavailable";
  }
  rs2::Canvas2dInfo sampling;
  if (!rs::canvas2d_sampling_run(g_state.rendering_method == "gl_compatibility", &sampling)) {
    return "canvas2d-sampling-unreadable";
  }
  sampling.version = g_rearm.canvas2d;
  g_stream.canvas2d = sampling;
  g_stream.clear_color_getter = table[slot];
  return std::string();
}

void stream_start() {
  g_stream.arm_t0_ns = monotonic_ns();
#if SCENEWIRE_DEV_PATHS
  if (g_hints.log != nullptr) {
    std::fclose(g_hints.log);
  }
#endif
  g_hints = HintState();  // every arm starts with an empty table
  // registration closes at the arm, whatever the
  // stream and live do next; a later grc_carrier_register returns -1 (`carrier-late`). Whatever
  // the set does not take is destroyed when this returns.
  g_live.registered = live::carrier_registry().close();
  struct DropUnstarted {
    ~DropUnstarted() { ext_carriers_drop_unstarted(); }
  } drop_unstarted;
  // Every exit: an arm that did not end open with its track hub serves no track credential (the
  // successful arm keeps the one tracks_write_credentials set), and no exit keeps the PEM copies.
  struct ArmExit {
    ~ArmExit() {
      if (!(g_stream.status == "open" && g_live.tracks != nullptr)) grc::audio::cue_credential_clear();
      scrub_tls_pem();
    }
  } arm_exit;
  const bool files = !g_stream.path.empty() || !g_stream.patch_path.empty();
  const std::string prepare_mode = env_string("GRC_TEXTURE_PREPARE_ONLY");
  const bool prepare_only = prepare_mode == "1";
  std::string prepare_error;
  if (!prepare_mode.empty() && prepare_mode != "0" && !prepare_only) {
    prepare_error = "GRC_TEXTURE_PREPARE_ONLY must be 0 or 1";
  } else if (prepare_only && (files || !g_live.listen.empty() ||
                              !env_string("GRC_RESOURCE_STORE_DIR").empty())) {
    prepare_error = "GRC_TEXTURE_PREPARE_ONLY cannot be combined with file sinks, a live listener or a resource store";
  } else if (prepare_only && env_string("GRC_TEXTURE_CACHE_DIR").empty()) {
    prepare_error = "GRC_TEXTURE_PREPARE_ONLY needs GRC_TEXTURE_CACHE_DIR";
  }
  if (!prepare_error.empty()) {
    log_line("stream: refused texture prepare (" + prepare_error + ")");
    g_stream.status = "refused";
    g_stream.reason = prepare_error;
    if (!g_live.listen.empty()) live_decided("refused", prepare_error);
    return;
  }
  if (!prepare_only && !files && g_live.listen.empty()) {
    return;
  }
  const char *sabotage_kind = GRC_TEST_SWITCH("GRC_SABOTAGE");
  const char *sabotage_frame = GRC_TEST_SWITCH("GRC_SABOTAGE_FRAME");
  const char *sabotage_op = GRC_TEST_SWITCH("GRC_SABOTAGE_OP");
#if SCENEWIRE_DEV_PATHS
  // Only the object callback path publishes from the draw hook. Leave the name
  // to the normal parser on other paths so they refuse it explicitly.
  if (g_iface.object_callbacks && sabotage_kind &&
      std::string(sabotage_kind) == "publish-before-draw") {
    g_stream.publish_before_draw = true;
    sabotage_kind = nullptr;
  }
#endif
  // G7n: a listener sabotage never reaches the stream's sabotage parser (nor the wire).
  if (is_listener_sabotage(sabotage_kind)) {
    g_live.listener_sabotage = sabotage_kind;
    sabotage_kind = nullptr;
  }
  // GRC_SABOTAGE_FRAME and GRC_SABOTAGE_OP are read only when GRC_SABOTAGE is set.
  const rs2::ParseResult sabotage =
      rs2::parse_sabotage(sabotage_kind, sabotage_kind != nullptr ? sabotage_frame : nullptr,
                          sabotage_kind != nullptr ? sabotage_op : nullptr);
  const char *root_size = rs::setting("GRC_ROOT_SIZE");
  RootSizePolicy policy = RootSizePolicy::Observe;
  int32_t presentation_wh[2] = {0, 0};
  if (!parse_root_size_policy(root_size, &policy, presentation_wh)) {
    const std::string error = std::string("invalid GRC_ROOT_SIZE=") + root_size +
                              " (expected observe, enforce-min-size or presentation:<W>x<H>)";
    log_line("stream: refused root size policy (" + error + ")");
    g_stream.status = "refused";
    g_stream.reason = error;
    if (!g_live.listen.empty()) {
      live_decided("refused", "stream refused: " + error);
    }
    return;
  }
  const char *shader_policy = grc::rs::setting("GRC_SHADER_POLICY");
  if (!parse_shader_policy(shader_policy, &g_stream.shader_policy)) {
    const std::string error = std::string("invalid GRC_SHADER_POLICY=") + shader_policy +
                              " (expected source, params, parametersOnly or exclude)";
    log_line("stream: refused shader policy (" + error + ")");
    g_stream.shader_policy = rs2::ShaderPolicy::Source;
    g_stream.status = "refused";
    g_stream.reason = error;
    if (!g_live.listen.empty()) {
      live_decided("refused", "stream refused: " + error);
    }
    return;
  }
  const char *unknown_item = grc::rs::env("GRC_UNKNOWN_ITEM");
  if (!parse_unknown_item_policy(unknown_item, &g_stream.unknown_item_policy)) {
    const std::string error = std::string("invalid GRC_UNKNOWN_ITEM=") + unknown_item +
                              " (expected strict or skip)";
    log_line("stream: refused unknown item policy (" + error + ")");
    g_stream.unknown_item_policy = rs2::UnknownItemPolicy::Strict;
    g_stream.status = "refused";
    g_stream.reason = error;
    if (!g_live.listen.empty()) {
      live_decided("refused", "stream refused: " + error);
    }
    return;
  }
  // Validate the stream version and apply the adoption and texture policies.
  {
    rs::Gate8Policy gate8;
    std::string error;
    const bool parsed = rs::parse_gate8_policy(
        grc::rs::env("GRC_STREAM_VERSION"), grc::rs::env("GRC_ADOPT"),
        grc::rs::env("GRC_TEXTURE_DECODE"), grc::rs::env("GRC_RESOURCE_FORMATS"), &gate8, &error);
    if (!parsed) {
      log_line("stream: refused gate 8 policy (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    // G8r: GRC_ADOPT_FAULT needs GRC_ADOPT=arm (rs_adopt.h AdoptFault).
    rs::AdoptFault adopt_fault = rs::AdoptFault::None;
    if (!rs::parse_adopt_fault(GRC_TEST_SWITCH("GRC_ADOPT_FAULT"), gate8.adopt, &adopt_fault, &error)) {
      log_line("stream: refused adoption fault (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    g_stream.adopt_fault = adopt_fault;
    // GRC_FREEZE_PARTICLES marks the seat particle-frozen. Read at arm;
    // off (the default) changes nothing, on is recorded in host evidence and gates the FRZ-P
    // sabotages. It never alters the wire (a frozen emitter still sends its config + events).
    if (!parse_freeze_particles(grc::rs::env("GRC_FREEZE_PARTICLES"), &g_stream.freeze_particles)) {
      const std::string error = std::string("invalid GRC_FREEZE_PARTICLES=") +
                                grc::rs::env("GRC_FREEZE_PARTICLES") + " (expected off or on)";
      log_line("stream: refused particle freeze (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    rs2::MeshDynamicPolicy mesh_dynamic;
    if (!rs::parse_mesh_dynamic_policy(grc::rs::env("GRC_MESH_DYNAMIC"),
                                      grc::rs::env("GRC_MESH_DYNAMIC_FRAMES"),
                                      grc::rs::env("GRC_MESH_DYNAMIC_MAX_BYTES"), &mesh_dynamic,
                                      &error)) {
      log_line("stream: refused mesh dynamic policy (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    g_stream.mesh_dynamic = mesh_dynamic;
    rs::DeliveryPolicy delivery;
    if (!rs::parse_delivery_policy(rs::setting("GRC_TEXTURE_DELIVERY"), &delivery, &error)) {
      log_line("stream: refused texture delivery policy (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    if (!rs::delivery_mode_implemented(delivery, &error)) {
      log_line("stream: refused texture delivery policy (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    bool opacity_maps = false;
    if (!rs::parse_opacity_maps(rs::env("GRC_OPACITY_MAPS"), &opacity_maps, &error)) {
      log_line("stream: refused opacity maps (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      return;
    }
    rs::texture_opacity_set_enabled(opacity_maps);
    rs::texture_delivery_set_policy(delivery);
    g_stream.policy.texture_delivery = rs::declare_texture_delivery(delivery);
    // Keep a block-compressed source's bytes when the selected delivery mode offers them.
    rs::texture_delivery_set_block(rs::mode_offers_block(delivery.mode));
    // Generated variants (UASTC or ASTC) encode lazily on their own pool.
    g_stream.basis = rs::mode_generates_variant(delivery.mode);
    g_stream.basis_config = rs::BasisConfig();
    if (g_stream.basis &&
        (!rs::parse_basis_config(grc::rs::env("GRC_TEXTURE_UASTC_LEVEL"),
                                grc::rs::env("GRC_TEXTURE_BASIS_MIN_PX"),
                                grc::rs::env("GRC_TEXTURE_ENCODE_WORKERS"),
                                grc::rs::env("GRC_TEXTURE_ENCODE_WAIT_FRAME"),
                                GRC_TEST_SWITCH("GRC_TEXTURE_ENCODE_FAULT"), &g_stream.basis_config,
                                &error, grc::rs::env("GRC_TEXTURE_ENCODE_DRAIN")) ||
         !rs::select_generated_codec(delivery.mode, &g_stream.basis_config, &error))) {
      log_line("stream: refused texture delivery policy (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    g_stream.basis_config.astc_opacity = prepare_only || opacity_maps;
    rs::texture_delivery_set_basis(g_stream.basis, g_stream.basis_config);
    // VS2 (viewport-surfaces-design.md D3): a bad GRC_VIEWPORTS / GRC_VIEWPORT_SABOTAGE (read at
    // load) refuses the stream here, like every other GRC_* value.
    if (!g_viewports.error.empty()) {
      log_line("stream: refused viewports policy (" + g_viewports.error + ")");
      g_stream.status = "refused";
      g_stream.reason = g_viewports.error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + g_viewports.error);
      }
      return;
    }
    if (g_rearm.canvas2d) {
      const std::string why = open_canvas2d();
      if (!why.empty()) {
        log_line("stream: refused canvas2d (" + why + ")");
        g_stream.status = "refused";
        g_stream.reason = why;
        if (!g_live.listen.empty()) {
          live_decided("refused", "stream refused: " + why);
        }
        return;
      }
    }
    // Viewport capture requires all twenty hooks and GRC_VIEWPORTS enabled.
    g_viewports.stream_live = hooks_viewports_live();
    g_stream.gate8 = gate8;
    g_stream.policy.decode = gate8.decode_engine ? rs2::TextureDecode::Engine : rs2::TextureDecode::Off;
    rs::texture_decode_set_enabled(gate8.decode_engine);
    rs::set_block_decoder(gate8.decode_engine ? &hooks_decode_block : nullptr);
  }
  // Texture workers can defer publication while a frame's resources are still pending.
  {
    rs::TextureWorkerConfig workers;
    std::string error;
    const bool workers_ok = rs::parse_texture_workers(
        grc::rs::env("GRC_TEXTURE_WORKERS"), grc::rs::env("GRC_TEXTURE_WORKER_MIN_BYTES"),
        grc::rs::env("GRC_TEXTURE_WORKER_DELAY_MS"), GRC_TEST_SWITCH("GRC_TEXTURE_WORKER_FAULT"), &workers,
        &error, rs::setting("GRC_TEXTURE_PENDING"));
    if (!workers_ok) {
      log_line("stream: refused texture workers (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    g_stream.workers = workers;
    g_stream.holdback = rs::HoldBack();
    hooks_set_texture_workers(rs::TextureWorkerConfig());  // sync until the pool runs
  }
  // GRT1 texture bodies are coded at rest with the host's HTTP
  // coding, GRC_HTTP_ENCODING (zstd by default, gzip, or off: nothing coded), where each is built
  // (rs_payload_rest.h). GRC_AT_REST_FAULT=keep-identity is served-at-rest's sabotage. Set here,
  // before any hook (or adoption) builds a body; never while no stream is armed.
  {
    std::vector<live::Coding> codings;
    std::string error;
    rs::RestConfig rest;
    bool rest_ok = parse_http_encoding(grc::rs::env("GRC_HTTP_ENCODING"), &codings, &error) &&
                   rs::parse_rest_fault(GRC_TEST_SWITCH("GRC_AT_REST_FAULT"), &rest.keep_identity,
                                        &error);
#if SCENEWIRE_DEV_PATHS
    if (rest_ok && rest.keep_identity && codings.empty()) {
      error = "GRC_AT_REST_FAULT=keep-identity needs GRC_HTTP_ENCODING=zstd or gzip";
      rest_ok = false;
    }
#endif
    if (!rest_ok) {
      log_line("stream: refused at-rest coding (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    rest.coding = codings.empty() ? rs::RestCoding::Identity
                                  : static_cast<rs::RestCoding>(codings.front());
    rest.sibling = codings.size() > 1 ? static_cast<rs::RestCoding>(codings[1]) : rs::RestCoding::Identity;
    rs::reset_rest_stats();
    rs::set_rest_main_thread();
    rs::set_rest_config(rest);
    g_stream.rest = rest;
    if (rest.sibling != rs::RestCoding::Identity) {
      siblings_open();  // a thread only once a served body needs the second coding
    }
    log_line(std::string("stream: at_rest=") + rs::rest_coding_token(rest.coding) +
             (rest.sibling != rs::RestCoding::Identity
                  ? std::string(" sibling=") + rs::rest_coding_token(rest.sibling)
                  : std::string()) +
             (rest.keep_identity ? " fault=keep-identity" : ""));
  }
  // The persisted cache is valid at every version. It only stands in for a derivation.
  // Unset, the cache is closed and nothing below it runs.
  {
    rs::CacheConfig cache;
    std::string error;
    if (!rs::parse_cache_config(grc::rs::env("GRC_TEXTURE_CACHE_DIR"),
                                grc::rs::env("GRC_TEXTURE_CACHE_MAX_BYTES"),
                                grc::rs::env("GRC_TEXTURE_CACHE_ENCODINGS"), &cache, &error) ||
        !rs::texture_cache().open(cache, &error)) {
      log_line("stream: refused texture cache (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    g_stream.texture_cache_max_bytes = cache.max_bytes;
    hooks_reset_texture_cache_notes();
  }
  // the mirror's caps are configuration. No wire change: a cap that is
  // hit is the existing `mirror-capacity` failure. Defaults keep every other session unchanged.
  {
    uint64_t max_items = 0;
    uint64_t max_commands = 0;
    std::string error;
    if (!env_non_negative("GRC_MIRROR_MAX_ITEMS", rs2::kMaxLiveItems, &max_items) ||
        max_items < 1 || max_items > (1u << 20)) {
      error = "invalid GRC_MIRROR_MAX_ITEMS=" + env_string("GRC_MIRROR_MAX_ITEMS") +
              " (expected an integer 1..1048576)";
    } else if (!env_non_negative("GRC_MIRROR_MAX_COMMANDS", rs2::kMaxCommandsPerItem,
                                 &max_commands) ||
               max_commands < 1 || max_commands > (1u << 20)) {
      error = "invalid GRC_MIRROR_MAX_COMMANDS=" + env_string("GRC_MIRROR_MAX_COMMANDS") +
              " (expected an integer 1..1048576)";
    }
    if (!error.empty()) {
      log_line("stream: refused mirror caps (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    g_stream.max_items = static_cast<size_t>(max_items);
    g_stream.max_commands = static_cast<size_t>(max_commands);
  }
  // VS2: viewports live for adoption and the node route (rs_adopt.h), set before the readiness
  // check below, which then also requires the viewport binds (a missing one refuses
  // `adopt-unavailable` here, up front). It also keeps the node map current from now on.
  rs::adopt_set_viewports_live(g_viewports.stream_live);
  // Every return below that leaves the stream unopened (a refusal, an open failure) turns it off
  // again, so node_added is disconnected and the node map emptied (adopt_set_viewports_live(false)).
  struct ViewportsLiveUndo {
    bool keep = false;
    ~ViewportsLiveUndo() {
      if (!keep) rs::adopt_set_viewports_live(false);
    }
  } viewports_live_undo;
  // adoption reads the scene tree, so it runs on the main thread only
  // (`adopt-thread`), and only when every method bind it needs exists at its 4.5.1 hash
  // (`adopt-unavailable`); both refuse before anything is published.
  if (g_stream.gate8.adopt) {
    std::string why;
    std::string detail;
    if (!rs::adopt_binds_ready(&detail)) {
      why = "adopt-unavailable: " + detail;
    } else if (!rs::adopt_on_main_thread(&detail)) {
      why = "adopt-thread: " + detail;
    }
    if (!why.empty()) {
      log_line("stream: refused adoption (" + why + ")");
      g_stream.status = "refused";
      g_stream.reason = why;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + why);
      }
      return;
    }
  }
#if SCENEWIRE_DEV_PATHS
  // GRC_HOOK_LOG (Q3d, G6r): on|off, default on.
  const std::string hook_log = env_string("GRC_HOOK_LOG");
  if (!hook_log.empty() && hook_log != "on" && hook_log != "off") {
    const std::string error = "invalid GRC_HOOK_LOG=" + hook_log + " (expected on or off)";
    log_line("stream: refused hook log mode (" + error + ")");
    g_stream.status = "refused";
    g_stream.reason = error;
    if (!g_live.listen.empty()) {
      live_decided("refused", "stream refused: " + error);
    }
    return;
  }
  g_stream.hook_log_on = hook_log != "off";
#endif
  // presentation:<W>x<H> under stretch `disabled` with W x H other
  // than the logical size would change layout, so the stream refuses to publish
  // (root-size-invalid) before anything is opened. One read-only root query decides it.
  if (policy == RootSizePolicy::Presentation) {
    const rs::RootInfo probe = rs::root_query_run();
    if (probe.content_scale_mode == 0 && (presentation_wh[0] != probe.logical_size[0] ||
                                          presentation_wh[1] != probe.logical_size[1])) {
      const std::string error =
          "root-size-invalid: GRC_ROOT_SIZE=" + std::string(root_size) +
          " under stretch disabled differs from the logical size " +
          std::to_string(probe.logical_size[0]) + "x" + std::to_string(probe.logical_size[1]);
      log_line("stream: refused root size policy (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
  }
  // The resource policy and the payload copy capability.
  // A stream never runs with texture copies it cannot
  // make, so either failure refuses to publish, as an invalid GRC_ROOT_SIZE does.
  {
    rs::FormatPolicy formats;
    uint64_t max_payload_bytes = 0;
    uint64_t inline_max_bytes = 0;
    std::string error;
    const char *payload_limit = grc::rs::env("GRC_RESOURCE_MAX_PAYLOAD_BYTES");
    if (!rs::parse_format_policy(grc::rs::env("GRC_RESOURCE_FORMATS"), &formats, &error) ||
        !rs::parse_max_payload_bytes(payload_limit, &max_payload_bytes, &error)) {
      // error says which variable
    } else if (!hooks_image_payload_available()) {
      error = "image-access-unavailable";
    } else if (!env_non_negative("GRC_RESOURCE_INLINE_MAX_BYTES", 0, &inline_max_bytes)) {
      error = "invalid GRC_RESOURCE_INLINE_MAX_BYTES (a decimal integer >= 0)";
    } else if (!env_positive("GRC_ADOPT_FRAME_BUDGET_US", 4000, &g_stream.adopt_frame_budget_us)) {
      error = "invalid GRC_ADOPT_FRAME_BUDGET_US (a decimal integer >= 1)";
    } else if (!env_positive("GRC_RESOURCE_BUDGET_BYTES", 512ull << 20,
                             &g_stream.budget_bytes)) {
      error = "invalid GRC_RESOURCE_BUDGET_BYTES (a decimal integer >= 1)";
    } else if (!env_positive("GRC_RESOURCE_HINT_BUDGET_BYTES", rs::hints::kDefaultBudgetBytes,
                             &g_hints.budget)) {
      error = "invalid GRC_RESOURCE_HINT_BUDGET_BYTES (a decimal integer >= 1)";
    } else if (!rs::hints::parse_sabotage(GRC_TEST_SWITCH("GRC_HINT_SABOTAGE"), &g_hints.sabotage,
                                          &error)) {
      // error names the variable
    } else if (!rs::parse_resource_hints(grc::rs::env("GRC_RESOURCE_HINTS"),
                                         &g_hints.mode, &error)) {
      // error names the variable
    } else {
      const char *paths = rs::env("GRC_RESOURCE_HINT_PATHS");
      if (g_hints.mode == rs::ResourceHintMode::Integrator) {
        g_hints.paths = rs::parse_resource_hint_paths(paths);
        g_hints.integrator_seen.resize(g_hints.paths.index.size());
        if (g_hints.paths.dropped != 0) {
          log_line("hints: GRC_RESOURCE_HINT_PATHS dropped " +
                   std::to_string(g_hints.paths.dropped) + " empty or non-res:// entries");
        }
        if (g_hints.paths.index.empty()) {
          log_line("hints: off because GRC_RESOURCE_HINT_PATHS has no res:// entries");
        }
      } else if (g_hints.mode == rs::ResourceHintMode::On && paths != nullptr) {
        log_line("hints: GRC_RESOURCE_HINT_PATHS ignored with GRC_RESOURCE_HINTS=on");
      }
      g_stream.store_dir = env_string("GRC_RESOURCE_STORE_DIR");
      if (!g_stream.store_dir.empty() && g_rearm.arm_index >= 2) {
        g_stream.store_dir += ".arm-" + std::to_string(g_rearm.arm_index);  // LS3
      }
      // A prepare-only arm has no transport. Allow large decoded inputs without
      // raising the default size of payloads published by streaming hosts.
      if (prepare_only && (payload_limit == nullptr || *payload_limit == '\0')) {
        max_payload_bytes = 128ull << 20;
      }
      const bool delivery_inline = inline_max_bytes >= max_payload_bytes;
      if (!g_stream.store_dir.empty() && !rs::is_absolute_path(g_stream.store_dir)) {
        error = "GRC_RESOURCE_STORE_DIR must be absolute";
      } else if (files && !delivery_inline && g_stream.store_dir.empty()) {
        // A recording whose payloads have nowhere to go.
        error = "resource-store-missing";
      }
    }
    if (error.empty() && env_string("GRC_RESOURCE_FORMATS").empty()) {
      // PM5 (render-stream.md "Particles"): /12's default policy also permits the four
      // float formats for textures at most 4 rows high; nothing changes below /12, and an
      // explicit GRC_RESOURCE_FORMATS is honoured as written.
      rs::enable_short_float_formats(&formats);
    }
    g_stream.policy.permitted_formats = formats.names;
    g_stream.policy.max_payload_bytes = max_payload_bytes;
    g_stream.policy.inline_max_bytes = inline_max_bytes;
    if (!error.empty()) {
      log_line("stream: refused resource policy (" + error + ")");
      g_stream.status = "refused";
      g_stream.reason = error;
      if (!g_live.listen.empty()) {
        live_decided("refused", "stream refused: " + error);
      }
      return;
    }
    hooks_set_resource_policy(formats, max_payload_bytes, g_rearm.rigid3d == 2);
    rs::texture_delivery_set_payload_limit(g_rearm.rigid3d == 2 ? max_payload_bytes : 0);
    // Transactions carry the host shader clock once a hooked or adopted shader uses TIME.
    // See render-stream.md "Transaction record".
    hooks_set_shader_time_carried(true);
    rs::mirror_instance().set_carry_shader_time(true);
    const rs::ShaderClock &clock = rs::shader_clock();
    log_line(std::string("shader-clock: carried; source=") + rs::shader_clock_source() +
#if SCENEWIRE_DEV_PATHS
             (clock.tree_delta_fault ? " (GRC_SHADER_CLOCK_FAULT=tree-delta)" : "") +
#endif
             " rollover=" + std::to_string(clock.rollover) +
             " start_frames_drawn=" + std::to_string(clock.start_drawn) + " ticks=" +
             std::to_string(clock.ticks) + " advanced=" + std::to_string(clock.advanced));
  }
  if (!sabotage.ok && !g_live.listen.empty()) {
    live_decided("refused", "sabotage refused: " + sabotage.error);
  }
  // Live configuration, decided before anything is opened.
  std::string live_host;
  uint16_t live_port = 0;
  rs2::LiveConfig live_config;
  // GRC_LIVE_MAX_CONNECTIONS (D13, G6r): the admission limit, since CAR1 a total across every
  // carrier (the CarrierSet's counter); the Hub itself already tracks every
  // connection independently.
  uint64_t live_max_connections = 1;
  // G2e: empty/None unless GRC_LIVE_AUTH=token successfully generates and writes one below.
  std::string live_auth_token;
  rs2::Auth live_auth = rs2::Auth::None;
  bool live_ok = sabotage.ok && !g_live.listen.empty();
  if (g_live.listen.empty() && !env_string("GRC_LIVE_TRACKS").empty()) {
    log_line("live: GRC_LIVE_TRACKS ignored (no GRC_LIVE_LISTEN)");  // TRK1 (Q8), like every GRC_LIVE_*
  }
  if (live_ok) {
    std::string why;
#if SCENEWIRE_DEV_PATHS
    const char *tap = grc::rs::env("GRC_LIVE_TAP_DIR");
    live_config.tap_dir = tap != nullptr ? std::string(tap) : std::string();
    if (!live_config.tap_dir.empty() && g_rearm.arm_index >= 2) {
      live_config.tap_dir = path_join(live_config.tap_dir,
                                      "arm-" + std::to_string(g_rearm.arm_index));
    }
#endif
    const std::string auth_mode = env_string("GRC_LIVE_AUTH");
    if (!live::parse_expose(grc::rs::env("GRC_LIVE_EXPOSE"), &g_live.expose, &why)) {
      // expose-invalid.
      live_ok = false;
    } else if (!parse_listen(g_live.listen, g_live.expose, "GRC_LIVE_LISTEN", &live_host, &live_port,
                             &why)) {
      live_ok = false;
    } else if (!env_positive("GRC_LIVE_MAX_MESSAGE_BYTES", 16u << 20,
                             &live_config.max_message_bytes)) {
      live_ok = false;
      why = "invalid GRC_LIVE_MAX_MESSAGE_BYTES (a decimal integer >= 1)";
    } else if (!env_positive("GRC_LIVE_HELLO_TIMEOUT_MS", 5000, &live_config.hello_timeout_ms)) {
      live_ok = false;
      why = "invalid GRC_LIVE_HELLO_TIMEOUT_MS (a decimal integer >= 1)";
    } else if (!parse_publish_fps(grc::rs::env("GRC_PUBLISH_FPS"), &live_config.publish_period_ns,
                                  &live_config.publish_target_fps)) {
      live_ok = false;
      why = "invalid GRC_PUBLISH_FPS (uncapped, or a decimal integer 1..240)";
    } else if (!env_positive("GRC_LIVE_MAX_CONNECTIONS", 1, &live_max_connections) ||
               live_max_connections > kLiveMaxConnections) {
      live_ok = false;
      why = invalid_live_max_connections();
#if SCENEWIRE_DEV_PATHS
    } else if (!live_config.tap_dir.empty() && !rs::is_absolute_path(live_config.tap_dir)) {
      live_ok = false;
      why = "GRC_LIVE_TAP_DIR must be absolute";
#endif
    } else if (const char *refusal = rigid3d_settings_refusal(
                   g_rearm.rigid3d, auth_mode, g_stream.policy.inline_max_bytes == 0,
                   g_stream.workers.publish_pending)) {
      // The load check again, on the values that configure this arm's listener: a process that
      // changed them after load must not serve version 2 without its token.
      live_ok = false;
      why = refusal;
    } else if (g_stream.policy.inline_max_bytes > kLiveInlineMaxBytes) {
      // Inline records over live share the credit window with the
      // transaction, so the threshold is capped at 1 MiB; bigger payloads go over HTTP.
      live_ok = false;
      why = "GRC_RESOURCE_INLINE_MAX_BYTES above " + std::to_string(kLiveInlineMaxBytes) +
            " with GRC_LIVE_LISTEN (inline over live is capped at 1 MiB)";
    } else if (!auth_mode.empty() && auth_mode != "none" && auth_mode != "token") {
      live_ok = false;
      why = "GRC_LIVE_AUTH must be none or token (got " + auth_mode + ")";
    } else if (!live::parse_allowed_origins(env_string("GRC_LIVE_ALLOWED_ORIGINS"),
                                            &g_live.allowed_origins, &why)) {
      // an allowlist entry that is not an exact origin refuses.
      live_ok = false;
      why = "origin-config-invalid: GRC_LIVE_ALLOWED_ORIGINS " + why;
    } else if (!live::check_expose(g_live.expose, auth_mode == "token", g_live.allowed_origins.size(),
                                   &why)) {
      // CAR2: lan-needs-token, lan-needs-origins.
      live_ok = false;
    } else if (!live_carriers_ok(&why)) {
      // only `ws` is built in; `wt` loads from the net module and registered carriers from the registry.
      live_ok = false;
    } else if (!env_positive("GRC_LIVE_CREDIT_WINDOW_MAX", rs2::kHostCreditWindow,
                             &live_config.credit_window_max) ||
               live_config.credit_window_max > rs2::kHostCreditWindow) {
      live_ok = false;
      why = "invalid GRC_LIVE_CREDIT_WINDOW_MAX (1..8)";
    } else if (!parse_http_encoding(grc::rs::env("GRC_HTTP_ENCODING"), &g_live.http_codings,
                                    &why)) {
      live_ok = false;
#if SCENEWIRE_DEV_PATHS
    } else if (g_live.listener_sabotage == "corrupt-coded-body" && g_live.http_codings.empty()) {
      live_ok = false;
      why = "sabotage corrupt-coded-body needs GRC_HTTP_ENCODING=zstd or gzip";
    } else if (g_live.listener_sabotage == "token-ignored" && auth_mode != "token") {
      live_ok = false;
      why = "sabotage token-ignored needs GRC_LIVE_AUTH=token";
    } else if (g_live.listener_sabotage == "window-overrun" &&
               !env_positive("GRC_SABOTAGE_FRAME", 1, &live_config.window_overrun_frame)) {
      // G7q: the frame the overrun starts at (default 1, from the first send).
      live_ok = false;
      why = "sabotage window-overrun: invalid GRC_SABOTAGE_FRAME (a positive frame)";
#endif
    } else if (!rs::live_coding::parse_env(rs::setting("GRC_LIVE_CODING"),
                                           &live_config.live_coding, &why)) {
      // W11t: the /11 live coding, default zstd-base.
      live_ok = false;
#if SCENEWIRE_DEV_PATHS
    } else if (g_live.listener_sabotage == "coding-wrong-prefix" &&
               live_config.live_coding != rs::live_coding::Coding::ZstdBase) {
      live_ok = false;
      why = "sabotage coding-wrong-prefix needs GRC_LIVE_CODING=zstd-base";
    } else if (g_live.listener_sabotage == "coding-wrong-prefix" &&
               !env_positive("GRC_SABOTAGE_FRAME", 1, &live_config.coding_wrong_prefix_frame)) {
      live_ok = false;
      why = "sabotage coding-wrong-prefix: invalid GRC_SABOTAGE_FRAME (a positive frame)";
    } else if (is_predict_sabotage(g_live.listener_sabotage) &&
               !env_positive("GRC_SABOTAGE_FRAME", 1, &live_config.predict_stale_frame)) {
      live_ok = false;
      why = "sabotage " + g_live.listener_sabotage +
            ": invalid GRC_SABOTAGE_FRAME (a positive frame)";
#endif
    } else if ((item_meta_configure(), !g_meta.config_ok)) {
      // the operator's grant, empty by default.
      live_ok = false;
      why = g_meta.config_error;
    } else if (!tracks_configure(&why)) {
      // the track checks, after every other live check.
      live_ok = false;
    }
    live_config.item_meta_grant = g_meta.grant;
    live_config.predict_zr = g_live.listener_sabotage == "zr-overrun"     ? rs13::ZrSabotage::Overrun
                             : g_live.listener_sabotage == "zr-short-run" ? rs13::ZrSabotage::ShortRun
                                                                          : rs13::ZrSabotage::None;
    live_config.item_meta_sabotage = g_meta.sabotage;
    // the hub's formation jobs run on one encode thread; the test
    // knob GRC_HC_FORMATION=inline runs them on the frame callback's thread instead (the wire is
    // byte-identical either way). GRC_HC_SABOTAGE=reorder: every job sends its transaction before
    // its resource records (receivers refuse the stream with resource-missing).
    {
      const char *formation = grc::rs::env("GRC_HC_FORMATION");
      live_config.formation = formation != nullptr && std::string(formation) == "inline"
                                  ? rs2::Formation::Inline
                                  : rs2::Formation::Thread;
      live_config.formation_wait = false;
      const char *hc = GRC_TEST_SWITCH("GRC_HC_SABOTAGE");
      live_config.reorder_frame = hc != nullptr && std::string(hc) == "reorder" ? 1 : 0;
      log_line(std::string("live: formation ") +
               (live_config.formation == rs2::Formation::Thread ? "thread" : "inline") +
               (live_config.reorder_frame != 0 ? " (sabotage reorder)" : ""));
    }
    g_live.credit_window_max = live_config.credit_window_max;
    g_live.live_coding = rs::live_coding::to_token(live_config.live_coding);
    g_live.serving.http_encoding =
        g_live.http_codings.empty() ? "off" : live::coding_token(g_live.http_codings[0]);
    g_live.serving.http_codings.clear();
    for (live::Coding coding : g_live.http_codings) {
      g_live.serving.http_codings.emplace_back(live::coding_token(coding));
    }
    // G2e: generated only once every other live setting is known good, so a usage error never
    // burns a token or writes evidence/live-token for a listener that will not actually start.
    // The token reaches API consumers in the `armed` info; evidence/live-token is written only
    // when an evidence folder is set.
    if (live_ok && auth_mode == "token") {
      live_auth_token = generate_live_token();
      const std::string token_path = path_join(g_state.evidence_dir, "live-token");
      if (g_state.evidence_ready && !write_file(token_path, live_auth_token)) {
        live_ok = false;
        why = "cannot write " + token_path;
        live_auth_token.clear();
      } else {
        if (g_state.evidence_ready) grc::rs::restrict_to_owner(token_path);
        live_auth = rs2::Auth::Bearer;
        live_config.auth_token = live_auth_token;  // G7n: checked against a /7 hello's token
        live_config.token_ignored = g_live.listener_sabotage == "token-ignored";
      }
    }
    if (live_ok && !g_live.track_config.kinds.empty() &&
        !tracks_write_credentials(live_auth_token, &why)) {
      live_ok = false;
    }
    if (!live_ok) {
      grc::audio::cue_credential_clear();
      scrub_tls_pem();
      g_live.track_config = rs::tracks::TrackConfig();
      live::gd_tracks_builtin_discard();  // TRK6: a prepared injector with no stream to serve
      live_decided("refused", why);
    }
  }
  if (sabotage.ok && !g_live.listener_sabotage.empty() && !live_ok) {
    // G7n: a listener sabotage with no listener to act on refuses to publish, as a live
    // sabotage without GRC_LIVE_LISTEN does.
    const std::string why =
        g_live.listen.empty()
            ? g_live.listener_sabotage + " needs GRC_LIVE_LISTEN"
            : g_live.listener_sabotage + " needs the live listener, which refused (" +
                  g_live.reason + ")";
    log_line("stream: refused sabotage (" + why + ")");
    g_stream.status = "refused";
    g_stream.reason = why;
    return;
  }
  if (sabotage.ok && !prepare_only && !files && !live_ok) {
    g_stream.status = "refused";
    g_stream.reason = "no file sink and no live listener (" + g_live.reason + ")";
    return;
  }
  if (sabotage.ok) {
    const rs2::SabotageKind kind = sabotage.config.kind;
    std::string why;
    const bool live_kind = kind == rs2::SabotageKind::DropMessage ||
                           kind == rs2::SabotageKind::IgnoreCredit ||
                           kind == rs2::SabotageKind::StaleCoalesce ||
                           kind == rs2::SabotageKind::DropResource ||
                           kind == rs2::SabotageKind::Unpin ||
                           kind == rs2::SabotageKind::RetainSuperseded;
    if (live_kind && !live_ok) {
      why = std::string(rs2::to_wire(kind)) + " needs GRC_LIVE_LISTEN";
    } else if (!files && (kind == rs2::SabotageKind::FreezeFrame ||
                          kind == rs2::SabotageKind::PerturbTransform ||
                          kind == rs2::SabotageKind::PatchDropItem ||
                          kind == rs2::SabotageKind::StaleTexture)) {
      why = std::string(rs2::to_wire(kind)) + " acts on the file publication; set a file sink";
    } else if (kind == rs2::SabotageKind::WrongHash &&
               (!files || g_stream.store_dir.empty())) {
      why = "wrong-hash acts on the resource store; set a file sink and GRC_RESOURCE_STORE_DIR";
    } else if ((kind == rs2::SabotageKind::FreezeDropEvents ||
                kind == rs2::SabotageKind::FreezeSendPositions) &&
               !g_stream.freeze_particles) {
      // they act on a particle-frozen seat only.
      why = std::string(rs2::to_wire(kind)) +
            " acts on a particle-frozen seat; set GRC_FREEZE_PARTICLES=on";
    } else if (kind == rs2::SabotageKind::PerturbDecode && !g_stream.gate8.decode_engine) {
      // it perturbs host-decoded payloads only.
      why = "perturb-decode acts on host-decoded textures; set GRC_TEXTURE_DECODE=engine";    } else if (kind == rs2::SabotageKind::SizeBeforeAdopt &&
               (!g_stream.gate8.adopt || policy != RootSizePolicy::Presentation)) {
      // it reorders the late presentation against adoption.
      why = "size-before-adopt orders the presentation size against adoption; set GRC_ADOPT=arm "
            "and GRC_ROOT_SIZE=presentation:<W>x<H>";
    } else if ((kind == rs2::SabotageKind::AdoptSkipState ||
                kind == rs2::SabotageKind::AdoptNoRedraw ||
                kind == rs2::SabotageKind::AdoptSkipLayers) &&
               !g_stream.gate8.adopt) {
      // they act on the arm-time adoption walk.
      why = std::string(rs2::to_wire(kind)) + " acts on the adoption walk; set GRC_ADOPT=arm";
    } else if ((kind == rs2::SabotageKind::AdoptRawShaderCode ||
                kind == rs2::SabotageKind::AdoptSkipParams) &&
               !g_stream.gate8.adopt) {
      // they act on adopted shaders and materials.
      why = std::string(rs2::to_wire(kind)) + " acts on adopted materials; set GRC_ADOPT=arm";
    }
    if (!why.empty()) {
      log_line("stream: refused sabotage (" + why + ")");
      g_stream.status = "refused";
      g_stream.reason = why;
      if (live_ok) {
        live_decided("refused", "sabotage refused: " + why);
      }
      return;
    }
    if (kind == rs2::SabotageKind::DropMessage) {
      live_config.drop_message_frame = sabotage.config.frame;
    } else if (kind == rs2::SabotageKind::IgnoreCredit) {
      live_config.ignore_credit_frame = sabotage.config.frame;
    } else if (kind == rs2::SabotageKind::StaleCoalesce) {
      live_config.stale_coalesce_frame = sabotage.config.frame;
    } else if (kind == rs2::SabotageKind::SpuriousTextureUpdate) {
      g_stream.spurious_frame = sabotage.config.frame;
    } else if (kind == rs2::SabotageKind::KeepCarried) {
      live_config.keep_carried = true;  // W11b: the publisher reads its own sabotage config
    } else if (kind == rs2::SabotageKind::PerturbInstance) {
      live_config.perturb_instance_frame = sabotage.config.frame;  // PM1 (the publisher's own too)
    } else if (kind == rs2::SabotageKind::PerturbSeed) {
      live_config.perturb_seed_frame = sabotage.config.frame;  // PM5 (the publisher's own too)
    }
  }
  if (!sabotage.ok) {
    log_line(std::string("stream: refused sabotage=") +
             (sabotage_kind != nullptr ? sabotage_kind : "") +
             (sabotage_frame != nullptr ? std::string(" frame=") + sabotage_frame
                                        : std::string()) +
             (sabotage_op != nullptr ? std::string(" op=") + sabotage_op : std::string()) + " (" +
             sabotage.error + ")");
    g_stream.status = "refused";
    g_stream.reason = sabotage.error;
    return;
  }

  rs2::Session session;
  session.version = rs2::ProtocolVersion::V24;
  session.materials.shader_policy = g_stream.shader_policy;
  session.session_id = rs2::generate_id();
  g_api_arm.session_id = session.session_id;
  g_api_arm.token = live_auth_token;
  g_api_arm.stream_version = rs2::kProtocolVersionNumber;
  session.engine.version_string = g_state.fp.version_string;
  session.engine.sha256 = g_state.fp.exe_sha256;
  session.engine.display_server = g_state.display_server;
  session.engine.rendering_driver = g_state.rendering_driver;
  session.engine.rendering_method = g_state.rendering_method;
  session.capture.calibrator_version =
      static_cast<uint32_t>(std::strtoul(g_state.calib.calibrator_version.c_str(), nullptr, 10));
  session.capture.hooks_planned = g_state.plan.planned;
  session.capture.hooks_omitted = g_state.plan.omitted;
  // A headless host (RasterizerDummy,
  // servers/display_server_headless.h:51) declares canvas_texture unsupported -- unless the opt-in
  // shim gives every CanvasTexture created while armed its own identity,
  // in which case it declares canvas_texture supported like a rendered host. The
  // mirror's RID() refusal below stays on either way: RID() in a texture draw is still ambiguous
  // on a headless host (a CanvasTexture created before arming, or no texture).
  const bool headless_host = g_state.display_server == "headless";
  const bool ct_synthesized = rs::canvas_texture_shim().armed();
  session.features = rs2::base_features(headless_host && !ct_synthesized);
  session.resources.mesh_dynamic = g_stream.mesh_dynamic;  // W11b: encoded at /11 only
  // each back-buffer setter leaves unobserved when its hook is
  // planned (a record without the slot omits the hook and keeps the method unobserved).
  rs2::observe_planned_backbuffer_setters(&session.features, session.capture.hooks_planned);
  if (g_rearm.canvas2d >= 3) {
    auto &features = session.features;
    std::erase(features.unobserved, "canvas_item_set_light_mask");
    features.item_state.insert(std::lower_bound(features.item_state.begin(), features.item_state.end(),
                                                "light_mask"), "light_mask");
    features.observed_unsupported_ops.insert(features.observed_unsupported_ops.end(),
        {"canvas_light_set_mode", "canvas_light_set_shadow_enabled", "canvas_light_set_texture",
         "viewport_attach_canvas"});
    std::sort(features.observed_unsupported_ops.begin(), features.observed_unsupported_ops.end());
  }
  if (hooks_multimesh_planned()) {
    // add_multimesh, the multimesh resource, and
    // canvas_item_add_multimesh no longer an observed unsupported op.
    rs2::observe_multimesh_features(&session.features);
  }
  if (hooks_particles_planned()) {
    // render-stream.md "Session record": add_particles, the particles resource, and
    // canvas_item_add_particles no longer an observed unsupported op.
    rs2::observe_particles_features(&session.features);
  }
  if (sabotage.config.kind != rs2::SabotageKind::None) {
    session.sabotage.kind = sabotage.config.kind;
    session.sabotage.frame = sabotage.config.frame;
    // render-stream.md "Session record": `op` is non-null exactly for omit-op.
    session.sabotage.has_op = sabotage.config.kind == rs2::SabotageKind::OmitOp;
    session.sabotage.op = session.sabotage.has_op ? sabotage.config.op : std::string();
  }
  session.unknown_item_policy = g_stream.unknown_item_policy;
  session.viewports = viewports_mode();
  session.canvas2d = g_stream.canvas2d;

  if (!stream_open_sink(g_stream.path, &g_stream.full_sink) ||
      !stream_open_sink(g_stream.patch_path, &g_stream.patch_sink)) {
    g_stream.status = "open-failed";
    g_stream.reason = "cannot open the recording";
    stream_drop_sinks();
    return;
  }
  if (files && !g_stream.store_dir.empty()) {
    g_stream.store = std::make_unique<rs::ResourceStore>();
    std::string error;
    if (!g_stream.store->open(g_stream.store_dir, &error)) {
      log_line("stream: " + error);
      g_stream.store.reset();
      g_stream.status = "open-failed";
      g_stream.reason = "resource-store-failed: " + error;
      stream_drop_sinks();
      return;
    }
  }
  // the file sinks' and the store's I/O leave the frame callback
  // for one writer thread, in submission order (the bytes on disk are unchanged).
  // GRC_FILE_WRITER=sync keeps it on the calling thread.
  if (files) {
    const std::string mode = env_string("GRC_FILE_WRITER");
    if (mode != "sync") {
      if (!mode.empty() && mode != "thread") {
        log_line("stream: ignoring GRC_FILE_WRITER=" + mode + " (thread | sync)");
      }
      g_stream.writer = std::make_unique<rs::FileWriter>();
      for (rs2::FileRecordSink *sink : {g_stream.full_sink.get(), g_stream.patch_sink.get()}) {
        if (sink != nullptr) {
          sink->set_writer(g_stream.writer.get());
        }
      }
      if (g_stream.store != nullptr) {
        g_stream.store->set_writer(g_stream.writer.get());
      }
    }
    log_line(std::string("stream: file_writer=") + (g_stream.writer != nullptr ? "thread" : "sync"));
  }

  // G8kw: the pool runs before the mirror sees any call, and until stream_finish() drained it.
  if (g_stream.workers.async()) {
    g_stream.workers_started =
        rs::texture_worker_pool().start(g_stream.workers.workers, g_stream.workers.delay_ms);
    hooks_set_texture_workers(g_stream.workers);
    rs::mirror_instance().set_publish_pending(g_stream.workers_started && g_stream.workers.publish_pending);
    log_line("stream: texture_workers=" + rs::texture_workers_name(g_stream.workers) +
             " min_bytes=" + std::to_string(g_stream.workers.min_bytes) +
             (g_stream.workers.delay_ms != 0
                  ? " delay_ms=" + std::to_string(g_stream.workers.delay_ms)
                  : std::string()) +
             (g_stream.workers.fault_publish_before_ready ? " fault=publish-before-ready"
                                                          : "") +
             (g_stream.workers_started ? "" : " (pool failed to start: copies stay synchronous)"));
  }
  // Decoded payloads may be held as recipes only when live receivers are all that reads bodies: files
  // and a store take every body, a prepare, drain or wait frame wants the encodes that read them now,
  // and the sabotages act on bodies as they are held.
  recipes_open(!g_live.listen.empty() && !files && !prepare_only && g_stream.workers_started &&
               !(g_stream.basis && (g_stream.basis_config.drain || g_stream.basis_config.wait_frame != 0)) &&
               sabotage.config.kind == rs2::SabotageKind::None && rs::has_block_decoder());
  rs::texture_memo().start(sabotage.config.kind != rs2::SabotageKind::PerturbDecode && !g_stream.rest.keep_identity);
  // G8ku: the encode pool, and the mirror's way to it, before the mirror sees any call.
  const bool live_basis_only = g_stream.basis && !files && !prepare_only &&
      !g_stream.basis_config.drain && g_stream.basis_config.wait_frame == 0;
  if (g_stream.basis) {
    const rs::BasisConfig config = g_stream.basis_config;
    const int worker_count = std::max(1, config.encode_workers);
    const auto limit = static_cast<std::size_t>(worker_count) * 2;
    g_stream.encoders_started = rs::texture_encode_pool().start(worker_count, 0);
    // G8kf: under GRC_TEXTURE_ENCODE_DRAIN the submit waits for room first (at most two jobs per
    // worker beside the mirror); it runs under the mirror's lock, which the encode workers never take.
    rs::mirror_instance().set_basis_submit([config, live_basis_only, limit](const rs::BasisJobPtr &job) {
      if (config.drain) {
        rs::texture_encode_pool().wait_outstanding_at_most(limit - 1);
      }
      return rs::submit_basis_job(job, config, live_basis_only ? limit : 0);
    }, live_basis_only, config.encode_workers > 0 || rs::texture_cache().enabled(),
       [] { return rs::texture_encode_pool().running(); });
    log_line("stream: " + rs::texture_delivery_policy().mode + " encode_workers=" +
             std::to_string(g_stream.basis_config.encode_workers) +
             (config.codec == rs::GeneratedCodec::Uastc
                  ? " uastc_level=" + std::to_string(config.uastc_level) : std::string()) +
             " min_px=" + std::to_string(g_stream.basis_config.min_px) +
             (g_stream.basis_config.wait_frame != 0
                  ? " wait_frame=" + std::to_string(g_stream.basis_config.wait_frame)
                  : std::string()) +
             (config.fault_perturb ? " fault=perturb-ktx2" : "") +
             (config.fault_corrupt ? " fault=corrupt-ktx2" : "") +
             (!g_stream.encoders_started ? " (encode pool failed to start: no " +
                  std::string(rs::generated_codec_name(config.codec)) + " variant)" :
              config.encode_workers == 0 ? " (one cache lookup worker)" : ""));
  }
  rs::mirror_enable(true);  // off -> on: a fresh mirror session
  // Before the root query, so every hook call the session sees is under the declared policy.
  rs::mirror_set_unknown_item_policy(g_stream.unknown_item_policy);
  // The root query and adoption walk can record viewport and proxy textures. Buffer viewport
  // taps until the hook log opens so it uses the same texture ids as the mirror.
  rs::mirror_instance().set_viewports(g_viewports.stream_live);
  if (g_viewports.stream_live) {
    rs::resource_log().hold_viewports_until_start();
    hooks_seed_mirror_scenarios(hooks_current_frame());  // D9: pre-arm instances, before the walk
  }
  g_viewports.node_route_calls = 0;
  g_viewports.node_route_bound = 0;
  rs::mirror_set_caps(g_stream.max_items, g_stream.max_commands);
  if (g_stream.unknown_item_policy == rs2::UnknownItemPolicy::Skip) {
    log_line("stream: unknown_item_policy=skip (unknown canvas/item RIDs are withheld, not failed)");
  }
  const rs::RootInfo before = rs::root_query_run();
  // Binds the root RIDs before the policy runs, so any viewport call the
  // min-size write causes is attributed to the root. A failure becomes the
  // sticky root-query-failed.
  rs::root_query_apply(before);
  // adoption runs here, after the root query and before the size policy,
  // because the policy's relayout reaches the hooks as ordinary calls on adopted items. The seam
  // is empty until G8a; the session still declares `adoption` so the wire is honest about intent.
  bool size_applied_early = false;
  if (g_stream.gate8.adopt) {
    // G8a: date every frame of an adopting session in the host's own main-loop iterations. A
    // library loaded at runtime (Q1a) would otherwise count from its load, so frame 1 would be the
    // iteration it armed in; Engine.get_process_frames() is the 0-based index of the iteration
    // running (it advances after the frame callback, main.cpp:4852), so the hooks stamp this
    // iteration's calls `process_frames + 1`, exactly as an extension loaded at startup does.
    const int64_t process_frames = rs::adopt_engine_process_frames();
    if (process_frames > 0 && static_cast<uint64_t>(process_frames) > g_state.frames_total) {
      g_state.frames_total = static_cast<uint64_t>(process_frames);
      hooks_set_frame(g_state.frames_total + 1);
    }
    rs::AdoptConfig adopt_config;
    adopt_config.arm_frame = g_state.frames_total + 1;  // the iteration the walk runs in
    // CG1: the back-buffer state is adopted exactly where its conditional hook is installed.
    const auto planned = [](const char *name) {
      return std::find(g_state.plan.planned.begin(), g_state.plan.planned.end(), name) !=
             g_state.plan.planned.end();
    };
    adopt_config.canvas_group = planned("canvas_item_set_canvas_group_mode");
    adopt_config.copy_to_backbuffer = planned("canvas_item_set_copy_to_backbuffer");
    adopt_config.identity_transform = planned("canvas_item_set_use_identity_transform");
    adopt_config.light_mask = planned("canvas_item_set_light_mask");
    switch (sabotage.config.kind) {
    case rs2::SabotageKind::AdoptSkipState: adopt_config.sabotage = rs::AdoptSabotage::SkipState; break;
    case rs2::SabotageKind::AdoptNoRedraw: adopt_config.sabotage = rs::AdoptSabotage::NoRedraw; break;
    case rs2::SabotageKind::AdoptSkipLayers: adopt_config.sabotage = rs::AdoptSabotage::SkipLayers; break;
    default: break;
    }
    // size-before-adopt applies the presentation size ahead of
    // the walk, so the relayout, stretch and oversampling it causes name RIDs nothing has adopted.
    if (sabotage.config.kind == rs2::SabotageKind::SizeBeforeAdopt) {
      rearm_record_min_size(before.window, presentation_wh);
      std::string early_detail;
      size_applied_early =
          rs::root_set_min_size(before, presentation_wh[0], presentation_wh[1], &early_detail);
      log_line("sabotage: size-before-adopt applied the presentation size before adoption");
    }
    // G8r (D6, D7): lazy resource adoption is on from the walk to the stream's end; the walk's
    // redraws (this iteration's flush) are the first hooked calls to name pre-arm resources.
    // LAR2: a headless display server runs the dummy RenderingServer (multimesh rules, O3).
    rs::canvas_texture_resolver_arm_begin();
    rs::adopt_resources_begin(g_stream.adopt_fault, g_state.display_server == "headless");
    // G8m (D11, D12): materials and shaders resolve after the hook log opens (below) and at every
    // frame boundary; the two Q5 sabotages act there.
    rs::adopt_materials_configure(
        sabotage.config.kind == rs2::SabotageKind::AdoptRawShaderCode
            ? rs::AdoptMaterialSabotage::RawShaderCode
            : sabotage.config.kind == rs2::SabotageKind::AdoptSkipParams
                  ? rs::AdoptMaterialSabotage::SkipParams
                  : rs::AdoptMaterialSabotage::None);
    const auto reload = rs::adopt_reload_at_arm();
#if SCENEWIRE_DEV_PATHS
    emit("reload.json", rs::adopt_reload_json(g_rearm.arm_index, adopt_config.arm_frame));
#endif
    log_line("reload: candidates=" + std::to_string(reload.candidates.total()) +
             " (released " + std::to_string(reload.candidates.released) + ", evicted " +
             std::to_string(reload.candidates.evicted) + ", residual " +
             std::to_string(reload.candidates.residual) + ") reloaded=" +
             std::to_string(reload.reloaded) + " refused=" + std::to_string(reload.refused.total()) +
             " released_no_path=" + std::to_string(reload.refused.released_no_path) +
             " us=" + std::to_string(reload.reload_us));
    const auto warm = rs::adopt_warm_at_arm(g_stream.arm_t0_ns, rs::texture_workers_name(g_stream.workers));
#if SCENEWIRE_DEV_PATHS
    emit("warm.json", rs::adopt_warm_json(g_rearm.arm_index, adopt_config.arm_frame));
#endif
    log_line("warm: queued=" + std::to_string(warm.queued) + " (reload " +
             std::to_string(warm.from_reload) + ", registry " + std::to_string(warm.from_registry) +
             ", cache " + std::to_string(warm.from_cache) + ") jobs=" + std::to_string(warm.jobs) +
             " sync=" + std::to_string(warm.sync_coded) + " skipped=" +
             (warm.skipped.empty() ? "-" : warm.skipped) + " us=" + std::to_string(warm.warm_queue_us));
    rs::adopt_stage_begin(g_stream.adopt_frame_budget_us, g_stream.arm_t0_ns);
    g_stream.adopt_stats = rs::adopt_at_arm(adopt_config);
    session.adoption.present = true;
    session.adoption.frame = static_cast<int32_t>(adopt_config.arm_frame);
    const rs::AdoptStats &a = g_stream.adopt_stats;
    log_line("adopt: frame=" + std::to_string(adopt_config.arm_frame) + " items=" +
             std::to_string(a.items) + " layers=" + std::to_string(a.layers) + " hidden=" +
             std::to_string(a.hidden) + " top_level=" + std::to_string(a.top_level) +
             " redraws=" + std::to_string(a.redraws) + " non_root_viewports=" +
             std::to_string(a.non_root_viewports) + " total_us=" +
             std::to_string(a.total_ns / 1000) +
             (a.error.empty() ? std::string() : " error=" + a.error));
  }
  rs::RootInfo after = before;
#if SCENEWIRE_DEV_PATHS
  bool enforce_called = false;
#endif
  bool enforce_ok = true;
  std::string enforce_detail;
  // render-stream.md "Session record": the declared presentation size -- the policy's W x H under
  // presentation:, the logical size otherwise.
  int32_t presentation_size[2] = {before.logical_size[0], before.logical_size[1]};
  if (policy == RootSizePolicy::Presentation) {
    presentation_size[0] = presentation_wh[0];
    presentation_size[1] = presentation_wh[1];
  }
  if (policy == RootSizePolicy::EnforceMinSize || policy == RootSizePolicy::Presentation) {
#if SCENEWIRE_DEV_PATHS
    enforce_called = true;
#endif
    if (!size_applied_early) {
      const int32_t set[2] = {policy == RootSizePolicy::Presentation ? presentation_wh[0]
                                                                     : before.logical_size[0],
                              policy == RootSizePolicy::Presentation ? presentation_wh[1]
                                                                     : before.logical_size[1]};
      rearm_record_min_size(before.window, set);
    }
    // size-before-adopt (G8h) already wrote it, ahead of the walk.
    const bool written =
        size_applied_early ? true
        : policy == RootSizePolicy::Presentation
            ? rs::root_set_min_size(before, presentation_wh[0], presentation_wh[1],
                                    &enforce_detail)
            : rs::root_enforce_min_size(before, &enforce_detail);
    if (!written) {
      enforce_ok = false;
    }
    // Read back what the write did; the declaration is always the after state.
    after = rs::root_query_run();
    rs::mirror_set_root(after.viewport_rid, after.canvas_rid, after.canvas_xform);
    if (!after.ok) {
      rs::mirror_fail_root_query(after.failed_step);
    }
  }
  if (policy != RootSizePolicy::Presentation) {
    presentation_size[0] = after.logical_size[0];
    presentation_size[1] = after.logical_size[1];
  }
  const rs2::HostSizeStatus host_status = rs::host_size_status(after, presentation_size);
  if (policy != RootSizePolicy::Observe && host_status != rs2::HostSizeStatus::Match) {
    enforce_ok = false;
    if (enforce_detail.empty()) {
      enforce_detail = std::string(rs2::to_wire(host_status)) + ": window " +
                       size_text(after.window_size) + ", visible " +
                       rect_size_text(after.visible_rect) + ", logical " +
                       size_text(after.logical_size) + ", presentation " +
                       size_text(presentation_size);
    }
  }
  if (host_status != rs2::HostSizeStatus::Match) {
    // the session-level
    // degenerate-host-size entry is present exactly when status != match.
    rs::mirror_set_degenerate_host_size(true);
  }
  if (!enforce_ok) {
    // The operator asked for a guarantee the
    // library could not give.
    rs::mirror_fail_root_size_enforce(enforce_detail);
  }
#if SCENEWIRE_DEV_PATHS
  emit("root.json", root_geometry_json(policy, before, after, host_status, enforce_called,
                                       enforce_ok, enforce_detail));
#endif
  log_line(std::string("root size: policy=") + rs2::to_wire(policy) +
           " logical=" + size_text(after.logical_size) + " window " +
           size_text(before.window_size) + " -> " + size_text(after.window_size) + " visible " +
           rect_size_text(before.visible_rect) + " -> " + rect_size_text(after.visible_rect) +
           " status=" + rs2::to_wire(host_status) +
           (enforce_ok ? std::string() : " ENFORCE FAILED (" + enforce_detail + ")"));
  const rs::RootInfo &root = after;
  // the root viewport's default texture filter and repeat, read
  // at arm as Viewport scene enums and mapped to the RenderingServer enums the setters use
  // (scene/main/viewport.cpp:3903-3925, :3934-3958). The hooks follow later changes.
  {
    static const rs2::Filter kFilters[] = {rs2::Filter::Nearest, rs2::Filter::Linear,
                                           rs2::Filter::LinearMipmaps,
                                           rs2::Filter::NearestMipmaps};
    static const rs2::Repeat kRepeats[] = {rs2::Repeat::Disabled, rs2::Repeat::Enabled,
                                           rs2::Repeat::Mirror};
    const int64_t filter = root.default_texture_filter >= 0 ? root.default_texture_filter
                                                             : before.default_texture_filter;
    const int64_t repeat = root.default_texture_repeat >= 0 ? root.default_texture_repeat
                                                             : before.default_texture_repeat;
    rs::mirror_instance().set_texture_defaults(
        filter >= 0 && filter < 4 ? kFilters[filter] : rs2::Filter::Default,
        repeat >= 0 && repeat < 3 ? kRepeats[repeat] : rs2::Repeat::Default);
  }
  rs::mirror_set_canvas_texture_headless(headless_host);
  rs::mirror_instance().set_recover(
      g_stream.gate8.adopt, g_stream.adopt_fault != rs::AdoptFault::HoldOffSkipRepublish,
      g_stream.gate8.adopt);
  if (sabotage.config.kind == rs2::SabotageKind::OmitUpdate) {
    rs::mirror_set_drop_frame(sabotage.config.frame);
  } else if (sabotage.config.kind == rs2::SabotageKind::OmitOp) {
    rs::mirror_set_omit_op(sabotage.config.op, sabotage.config.frame);
  } else if (sabotage.config.kind == rs2::SabotageKind::PerturbGlyph) {
    rs::mirror_set_perturb_glyph(sabotage.config.frame);
  } else if (sabotage.config.kind == rs2::SabotageKind::PerturbVertex) {
    rs::mirror_set_perturb_vertex(sabotage.config.frame);
  } else if (sabotage.config.kind == rs2::SabotageKind::PerturbShader) {
    rs::mirror_set_perturb_shader(sabotage.config.frame);
  }
  {
    rs::Mirror::V11Options v11;
    v11.mesh_dynamic = g_stream.mesh_dynamic;
    v11.cv_churn = sabotage.config.kind == rs2::SabotageKind::CvChurn;
    v11.stale_dynamic_frame =
        sabotage.config.kind == rs2::SabotageKind::StaleDynamic ? sabotage.config.frame : 0;
    // HC2 test knob (never declared on the wire): GRC_HC_SABOTAGE=rerecord-stale.
    const char *hc_sabotage = GRC_TEST_SWITCH("GRC_HC_SABOTAGE");
    v11.rerecord_stale = hc_sabotage != nullptr && std::string(hc_sabotage) == "rerecord-stale";
    rs::mirror_instance().set_v11(v11);
    hints_start();
    // HC4a test knobs (never declared on the wire): the shadow oracle, GRC_HC_SHADOW=1 (every
    // snapshot also built by the full walk and compared, the stream ended at the first
    // difference), and the sabotages
    // GRC_HC_SABOTAGE=hc-skip-dirty / hc-stale-derived.
    const char *hc_shadow = grc::rs::env("GRC_HC_SHADOW");
    g_hc_shadow = hc_shadow != nullptr && std::string(hc_shadow) == "1";
    g_hc_shadow_budget.clear();
    rs::mirror_instance().set_hc_shadow(g_hc_shadow);
    const std::string hc_sabotage_name = hc_sabotage != nullptr ? hc_sabotage : "";
    rs::mirror_instance().set_hc_sabotage(hc_sabotage_name == "hc-skip-dirty",
                                          hc_sabotage_name == "hc-stale-derived");
    // HC4b: hc-skip-dirty-texture, and the inline threshold the snapshots' name index counts at.
    rs::mirror_instance().set_hc_sabotage_texture(hc_sabotage_name == "hc-skip-dirty-texture");
    rs::mirror_instance().set_inline_max(g_stream.policy.inline_max_bytes);
    if (g_hc_shadow || hc_sabotage_name.rfind("hc-", 0) == 0) {
      log_line("stream: hc4a shadow=" + std::string(g_hc_shadow ? "on" : "off") +
               (hc_sabotage_name.empty() ? std::string() : " sabotage=" + hc_sabotage_name));
    }
    // Capture multimeshes when their full hook family is available.
    rs::Mirror::MultimeshOptions mm;
    mm.enabled = hooks_multimesh_planned();
    mm.max_payload_bytes = g_stream.policy.max_payload_bytes;
    mm.stale_buffer_frame =
        sabotage.config.kind == rs2::SabotageKind::StaleBuffer ? sabotage.config.frame : 0;
#if SCENEWIRE_DEV_PATHS
    mm.state_notes = mm.enabled;
#endif
    rs::mirror_set_multimesh(mm);
    // Capture particle commands when their full hook family is available.
    rs::Mirror::ParticlesOptions pt;
    pt.enabled = hooks_particles_planned();
#if SCENEWIRE_DEV_PATHS
    pt.state_notes = pt.enabled;
#endif
    pt.drop_restart_frame =
        sabotage.config.kind == rs2::SabotageKind::DropRestart ? sabotage.config.frame : 0;
    pt.drop_events_frame =
        sabotage.config.kind == rs2::SabotageKind::FreezeDropEvents ? sabotage.config.frame : 0;
    pt.send_positions_frame =
        sabotage.config.kind == rs2::SabotageKind::FreezeSendPositions ? sabotage.config.frame : 0;
    rs::mirror_set_particles(pt);
  }
  // perturb-decode acts in the decode seam, before the hook hashes.
  rs::texture_decode_set_perturb(
      sabotage.config.kind == rs2::SabotageKind::PerturbDecode ? sabotage.config.frame : 0);
  // the declared shader-source policy.
  rs::mirror_set_shader_policy(g_stream.shader_policy);
  if (g_stream.shader_policy != rs2::ShaderPolicy::Source) {
    log_line(std::string("stream: shader_policy=") + rs2::to_wire(g_stream.shader_policy));
  }
  // render-stream.md "Session record": `viewport` and the blocks, all read
  // after the root-size policy.
  fill_capture_session_viewport(session, root, policy, presentation_size, host_status);
  g_presentation = {policy, session.viewport.presentation_size, std::nullopt};
  g_api_arm.root_size = size_text(presentation_size);
  rebase_mirror_viewport(root);
  log_line("viewport: presentation=" + size_text(presentation_size) + " oversampling=" +
           std::to_string(root.font_oversampling) + " snap_2d=" +
           (root.snap_2d_transforms ? "T" : "-") + (root.snap_2d_vertices ? "V" : "-") +
           " stretch_transform=[" + std::to_string(root.stretch_transform[0]) + "," +
           std::to_string(root.stretch_transform[3]) + "]");

  if (files) {
    g_stream.publisher = std::make_unique<rs2::Publisher>(
        g_stream.full_sink.get(), g_stream.patch_sink.get(), sabotage.config, g_stream.policy,
        g_stream.store.get());
    item_meta_configure();
    if (!g_meta.file.empty()) {
      g_stream.publisher->set_item_meta(g_meta.file);  // TAG1: GRC_ITEM_META_FILE (a /13 sink)
    }
#if SCENEWIRE_DEV_PATHS
    g_stream.publisher->set_resource_events([](const char *op, const std::string &hash,
                                               uint64_t bytes, bool ok, uint64_t frame) {
      rs::TapContext ctx;
      ctx.frame = frame;
      ctx.t_ns = monotonic_ns();
      ctx.main_thread = true;
      rs::resource_log().resource_event(ctx, op, hash, bytes, ok ? "ok" : "failed");
    });
#endif
    // with the P3-CAP writer, the lanes' records and
    // transactions are formed on it too (GRC_HC_FORMATION=inline keeps them here).
    const char *formation = grc::rs::env("GRC_HC_FORMATION");
    if (g_stream.writer != nullptr &&
        !(formation != nullptr && std::string(formation) == "inline")) {
      g_stream.publisher->set_former(g_stream.writer.get());
    }
    log_line(std::string("stream: lane formation ") +
             (g_stream.writer != nullptr &&
                      !(formation != nullptr && std::string(formation) == "inline")
                  ? "writer"
                  : "inline"));
    if (!g_stream.publisher->start(session)) {
      log_line("stream: cannot write the session record");
      rs::mirror_enable(false);
      stream_drop_sinks();
      g_stream.publisher.reset();
      g_stream.status = "open-failed";
      g_stream.reason = "session write failed";
      if (live_ok) {
        live_decided("refused", "stream open failed");
      }
      return;
    }
  }
  if (live_ok) {
    live::ServerConfig server_config;
    server_config.host = live_host;
    server_config.port = live_port;
    // One viewer by default. An upgrade beyond GRC_LIVE_MAX_CONNECTIONS gets 503.
    server_config.max_clients = static_cast<std::size_t>(live_max_connections);
    server_config.max_http_clients = live::http_clients_for_viewers(server_config.max_clients);
    server_config.tls = g_live.tls.get();  // CAR4 (D12): wss beside ws when a pair is set
    server_config.lan_plaintext = g_live.lan_plaintext;  // D12: plain ws for LAN pages too
    server_config.subprotocols = rs::gate8_live_subprotocols();
    server_config.hello_token_subprotocols = server_config.subprotocols;
    {
      // Report the view offer before adding any track subprotocols.
      std::string names;
      for (const std::string &name : server_config.subprotocols) {
        names += (names.empty() ? "" : ",") + name;
      }
      log_line("live: subprotocols " + names);
    }
    server_config.auth_token = live_auth_token;  // G2e: empty unless GRC_LIVE_AUTH=token.
    server_config.allowed_origins = g_live.allowed_origins;  // G7n
    server_config.allow_non_loopback = g_live.expose == live::Expose::Lan;  // CAR2 (checked above)
    server_config.enforce_origins = g_live.listener_sabotage != "accept-any-origin";
    server_config.cors_headers = g_live.listener_sabotage != "no-cors";
    server_config.codings = g_live.http_codings;  // G8kz
    server_config.corrupt_coded_body = g_live.listener_sabotage == "corrupt-coded-body";
    const bool tracks_on = !g_live.track_config.kinds.empty();
    if (tracks_on) {
      // matched after every view subprotocol, admitted from the
      // track pool. Off: neither member is touched (T3).
      server_config.track_subprotocols = {rs::tracks::kTrackSubprotocolV1};
      if (std::find(g_live.track_config.kinds.begin(), g_live.track_config.kinds.end(),
                    rs::tracks::kKindAudio) != g_live.track_config.kinds.end()) {
        server_config.track_subprotocols.push_back(rs::tracks::kAudioSubprotocolV1);
      }
      server_config.max_tracks = static_cast<std::size_t>(g_live.max_tracks);
    }
    g_live.http_coding_on = !g_live.http_codings.empty();
    g_live.address = live_host;
    std::string error;
    // G2c2: the served payloads answer every resource GET on this listener.
    g_live.served = std::make_unique<rs::ServedResources>();
    g_live.served->set_sibling_submit(sibling_submit);
    // HC4b: the serve-skip sabotage and the serving half of the shadow oracle.
    {
      const char *hc = GRC_TEST_SWITCH("GRC_HC_SABOTAGE");
      g_live.served->set_serve_skip(hc != nullptr && std::string(hc) == "serve-skip");
      const char *shadow = grc::rs::env("GRC_HC_SHADOW");
      g_live.served->set_shadow(shadow != nullptr && std::string(shadow) == "1");
    }
    if (sabotage.config.kind == rs2::SabotageKind::Unpin) {
      g_live.served->set_unpin_frame(sabotage.config.frame);
    } else if (sabotage.config.kind == rs2::SabotageKind::DropResource) {
      g_live.served->set_drop_frame(sabotage.config.frame);
    } else if (sabotage.config.kind == rs2::SabotageKind::RetainSuperseded) {
      g_live.served->set_retain_superseded_frame(sabotage.config.frame);
    }
    g_live.serving.budget_bytes = g_stream.budget_bytes;
    // the set owns the server as carrier `ws`, index 0; the
    // admission limit becomes the set's total (D6). The 2-second flush budget is the stop's.
    {
      live::CarrierServices services;
      services.auth_token = live_auth_token;
      services.allowed_origins = g_live.allowed_origins;
      services.enforce_origins = server_config.enforce_origins;
      services.resources = g_live.served.get();
      if (std::find(g_live.track_config.kinds.begin(), g_live.track_config.kinds.end(), "audio") != g_live.track_config.kinds.end()) {
        g_live.audio_resources = std::make_unique<audio::AudioResources>(*g_live.served);
        services.resources = g_live.audio_resources.get();
      }
      services.log = [](int, const std::string &line) { log_line(line); };
      // grc_carrier_host_v1.config (grc_carrier.h): what a C ABI carrier may read.
      {
        auto join = [](const std::vector<std::string> &v) {
          std::string out;
          for (const std::string &x : v) out += (out.empty() ? "" : ",") + x;
          return out;
        };
        auto hostport = [](const std::string &host, uint16_t port) {
          return (host.find(':') != std::string::npos ? "[" + host + "]" : host) + ":" +
                 std::to_string(port);
        };
        std::map<std::string, std::string> &c = services.config;
        c["listen"] = g_live.listen;
        c["expose"] = g_live.expose == live::Expose::Lan ? "lan" : "loopback";
        c["path"] = server_config.path;
        c["subprotocols"] = join(server_config.subprotocols);
        c["hello_token_subprotocols"] = join(server_config.hello_token_subprotocols);
        c["max_inbound_text"] = std::to_string(server_config.max_inbound_text);
        c["max_queued_bytes"] = std::to_string(server_config.max_queued_bytes);
        // D9: GRC_LIVE_LISTEN's host and port number unless GRC_LIVE_WT_LISTEN says otherwise
        // (port 0 stays 0: wt binds its own ephemeral UDP port).
        c["wt_listen"] = g_live.wt_listen.empty() ? hostport(live_host, live_port) : g_live.wt_listen;
        c["wt_cert"] = g_live.wt_cert;
        if (!g_live.wt_congestion.empty()) c["wt_congestion"] = g_live.wt_congestion;
        if (!g_live.tls_cert.empty()) {
          c["tls_cert"] = g_live.tls_cert;
          c["tls_key"] = g_live.tls_key;
        }
        // The PEM text reaches a carrier only when `wt` serves the consumer's certificate, and
        // only while it starts (CarrierSet scrubs start-only keys once start() returns).
        if (!g_live.tls_cert_pem.empty() && g_live.wt_cert == "tls") {
          c["tls_cert_pem"] = g_live.tls_cert_pem;
          c["tls_key_pem"] = g_live.tls_key_pem;
        }
        if (g_state.evidence_ready) c["evidence_dir"] = g_state.evidence_dir;
        if (tracks_on) c["track_subprotocols"] = join(server_config.track_subprotocols);  // TRK1
      }
      g_live.carriers = std::make_unique<live::CarrierSet>(
          static_cast<std::size_t>(live_max_connections), std::move(services),
          tracks_on ? static_cast<std::size_t>(g_live.max_tracks) : 0);
      bool added = false;
      if (g_live.ws_enabled) {
        auto ws = std::make_unique<live::WsCarrier>(server_config,
            g_live.audio_resources ? static_cast<live::ResourceSource *>(g_live.audio_resources.get()) : g_live.served.get(), 2000);
        g_live.ws = ws.get();
        if (g_live.carriers->add(live::kCarrierWs, std::move(ws), &error)) {
          added = true;
        } else {
          g_live.ws = nullptr;
        }
      }
      // carrier `wt`, index 1, from the net module. A
      // failure to make it is recorded like a failed start; the others still serve.
      if (g_live.wt_enabled) {
        std::string wt_error;
        std::unique_ptr<live::NetWtCarrier> wt = live::NetWtCarrier::create(g_live.net_module, &wt_error);
        if (wt == nullptr || !g_live.carriers->add(live::kCarrierWt, std::move(wt), &wt_error)) {
          log_line("live: wt not added (" + wt_error + ")");
        } else {
          added = true;
        }
      }
      // every listed consumer carrier at its registered index
      // (2..255, registration order). Unlisted ones are destroyed when stream_start returns.
      {
        std::vector<std::string> listed;
        std::string ignored;
        live::parse_carrier_list(grc::rs::env("GRC_LIVE_CARRIERS"), &listed, &ignored);
        for (auto it = g_live.registered.begin(); it != g_live.registered.end();) {
          if (std::find(listed.begin(), listed.end(), it->name) == listed.end()) {
            ++it;
            continue;
          }
          std::string ext_error;
          const grc_carrier_v1 vtable = it->vtable;
          const std::string name = it->name;
          const std::uint8_t index = it->index;
          it = g_live.registered.erase(it);  // the AbiCarrier owns it from here
          std::unique_ptr<live::AbiCarrier> ext = live::AbiCarrier::adopt(&vtable, &ext_error);
          if (ext == nullptr) {
            log_line("live: carrier " + name + " not added (" + ext_error + ")");
            vtable.destroy(vtable.self);  // registered, so destroy is non-null
            continue;
          }
          if (!g_live.carriers->add(index, std::move(ext), &ext_error)) {
            log_line("live: carrier " + name + " not added (" + ext_error + ")");  // destroyed
            continue;
          }
          added = true;
        }
      }
      if (!added && error.empty()) error = "no carrier could be added";
      if (!added) g_live.ws = nullptr;
    }
    const bool carriers_started = g_live.carriers != nullptr && g_live.carriers->start(&error);
    scrub_tls_pem();  // the TLS context and the started carriers hold what they need
    if (!carriers_started) {
#if SCENEWIRE_DEV_PATHS
      emit_live_carriers();
#endif
      g_live.carriers.reset();
      g_live.ws = nullptr;
      live_decided(error == "non-loopback" ? "refused" : "failed", error);
      if (!files) {
        rs::mirror_enable(false);
        g_stream.status = "open-failed";
        g_stream.reason = "live listener failed: " + error;
        return;
      }
    } else {
      // live.json's address and port stay the `ws` listener's (D13), null without `ws` (CAR6).
      if (g_live.ws != nullptr && g_live.carriers->started(live::kCarrierWs)) {
        g_live.port = g_live.ws->port();
      } else {
        g_live.address.clear();
      }
      rs2::Session tmpl = session;
      tmpl.stream = rs2::StreamInfo();
      // G2c2: every live connection follows the configured policy; out-of-band payloads come
      // from GET /resources/sha256/<hash> on this listener.
      tmpl.resources = rs2::resources_info(g_stream.policy, rs2::Fetch::Http);
      tmpl.resources.auth = live_auth;  // G2e: "bearer" exactly when GRC_LIVE_AUTH=token.
      tmpl.resources.mesh_dynamic = g_stream.mesh_dynamic;  // W11b: encoded at /11 only
      live_config.rigid3d = g_rearm.rigid3d;
      live_config.canvas2d = g_rearm.canvas2d;
      if (g_api_arm.capture_frames) {
        live_config.capture_selected = [](const rs2::Session &selected, std::uint64_t frame,
                                          std::uint64_t seq) {
          if (g_api->phase() != cap::State::Armed || selected.session_id != g_api_arm.session_id) return;
          g_api->queue({"capture_selected", {cap::Value::Object{
              {"session_id", selected.session_id}, {"frame", std::int64_t(frame)},
              {"connection", std::int64_t(selected.stream.connection)},
              {"stream_id", selected.stream.stream_id}, {"seq", std::int64_t(seq)}}}});
        };
      }
      g_live.hub = std::make_unique<rs2::Hub>(g_live.carriers.get(), live_config, tmpl);
      if (live_basis_only) {
        g_live.hub->set_basis_demand_observer([](rs::BasisDemand demand) {
          rs::mirror_instance().update_live_basis_demand(demand);
        });
      }
      g_live.hub->set_decoded_demand_observer([](const rs::DecodedDemand &demand) {
        if (g_live.served != nullptr) g_live.served->set_decoded_demand(demand);
      });
      g_live.hub->set_whole_bodies_ready([] {
        return g_live.served == nullptr || g_live.served->whole_bodies_ready();
      });
      g_live.hub->set_observer([](const rs2::ConnEvent &e) {
        if (e.kind == rs2::ConnEvent::Connected) {
          g_api->client_connected(e.connection, {{"carrier", e.carrier},
              {"version", std::int64_t(e.version)}, {"origin", e.origin}});
        } else {
#if SCENEWIRE_DEV_PATHS
          if (g_rearm.rigid3d) g_stream.rigid3d.delayed.reset();
#endif
          g_api->client_left(e.connection, e.reason);
        }
      });
      if (tracks_on) {
        // TRK1: the view Hub's hello timeout and the carrier's text cap apply to tracks too.
        rs::tracks::TrackConfig tc = g_live.track_config;
        tc.hello_timeout_ms = live_config.hello_timeout_ms;
        tc.max_message_bytes = server_config.max_inbound_text;
#if SCENEWIRE_DEV_PATHS
        tc.tap_dir = live_config.tap_dir;
#endif
        g_live.tracks = std::make_unique<rs::tracks::TrackHub>(
            std::move(tc), *g_live.carriers, [](const std::string &line) { log_line(line); });
        std::string kinds;
        for (const std::string &k : g_live.track_config.kinds) kinds += (kinds.empty() ? "" : ",") + k;
        log_line("live: tracks kinds=" + kinds + " max_tracks=" + std::to_string(g_live.max_tracks) +
                 " rate=" + std::to_string(g_live.track_config.rate_per_s) +
                 " keepalive_ms=" + std::to_string(g_live.track_config.keepalive_ms) +
                 (g_live.track_config.caps == rs::tracks::CapsMode::Hmac ? " caps=hmac" : " caps=shared") +
                 (g_live.track_config.sabotage != rs::tracks::Sabotage::None
                      ? std::string(" sabotage=") + rs::tracks::sabotage_name(g_live.track_config.sabotage)
                      : std::string()));
      }
      live_decided("listening", std::string());
#if SCENEWIRE_DEV_PATHS
      emit_live_carriers();
      refresh_live_tracks();
#endif
      // TRK6: the built-in injector holds `input` before any script receiver can attach.
      if (!g_live.track_config.inject_mode.empty()) {
        std::string inject_why;
        if (!live::gd_tracks_builtin_bind(g_live.tracks.get(), &inject_why)) {
          log_line("live: built-in input injection could not bind: " + inject_why);
        } else {
          log_line("live: built-in input injection mode=reference addon_sha256=" +
                   g_live.track_config.inject_addon_sha256);
        }
      }
      // TRK2 (rs_tracks_gd.h): RenderStreamTrack receivers bound before the arm join the hub now
      // (null with tracks off: they report `not-granted`).
      live::gd_tracks_attach(g_live.tracks.get());
    }
  }
  g_stream.status = "open";
  viewports_live_undo.keep = true;
  resources_start(root.viewport_rid);
  if (g_stream.gate8.adopt) {
    // every adopted item's material, shader and instance
    // parameters, through the hooks' own paths now that the hook log is open; still this
    // iteration, before the first transaction.
    rs::adopt_materials_at_arm();
    const rs::AdoptMaterialStats ms = rs::adopt_material_stats();
    log_line("adopt: materials=" + std::to_string(ms.materials) + " shaders=" +
             std::to_string(ms.shaders) + " include_refused=" +
             std::to_string(ms.shaders_include_refused) + " instance_params=" +
             std::to_string(ms.instance_params) + " refused=" +
             std::to_string(ms.materials_refused) + " node_map=" +
             (ms.node_map_connected ? "connected" : "unconnected") +
             " us=" + std::to_string(ms.arm_ns / 1000));
  }
  const char *resources_path = "<off>";
#if SCENEWIRE_DEV_PATHS
  if (g_stream.resources_file != nullptr) resources_path = g_stream.resources_path.c_str();
#endif
  const rs2::Publisher *publisher = g_stream.publisher.get();
  const auto stream_id = [publisher](rs2::Encoding encoding) {
    return publisher != nullptr && publisher->has_sink(encoding)
               ? publisher->session(encoding).stream.stream_id
               : std::string("-");
  };
  log_line("stream: open full=" + (g_stream.path.empty() ? std::string("<off>") : g_stream.path) +
           " full_stream=" + stream_id(rs2::Encoding::Full) +
           " patch=" + (g_stream.patch_path.empty() ? std::string("<off>") : g_stream.patch_path) +
           " patch_stream=" + stream_id(rs2::Encoding::Patch) + " session=" + session.session_id +
           " root_query=" + (root.ok ? std::string("ok") : "failed at " + root.failed_step) +
           " live=" +
           (g_live.hub != nullptr ? g_live.address + ":" + std::to_string(g_live.port)
                                  : std::string("<off>")) +
           " auth=" + (live_auth == rs2::Auth::Bearer ? std::string("bearer") : std::string("none")) +
           " origins=" + std::to_string(g_live.allowed_origins.size()) +
           (g_live.listener_sabotage.empty() ? std::string()
                                             : " listener_sabotage=" + g_live.listener_sabotage) +
           " sabotage=" + sabotage_text(sabotage.config) + " resources=" + resources_path);
}

}  // namespace entry_impl

}  // namespace grc
