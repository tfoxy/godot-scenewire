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

IdentityDigest g_identity_digest;

IdentityEvent g_identity_event;

uint64_t g_identity_load_ns = 0;

Stream g_stream;

ItemMetaState g_meta;

ViewportsState g_viewports;

HintState g_hints;

Rearm g_rearm;

SwapCycle g_swap;

// G7n: the GRC_SABOTAGE kinds that act on the listener only (see the header comment).
bool is_listener_sabotage(const char *kind) {
  if (kind == nullptr) {
    return false;
  }
  const std::string text(kind);
  return text == "no-cors" || text == "accept-any-origin" || text == "token-ignored" ||
         text == "window-overrun" || text == "corrupt-coded-body" ||
         text == "coding-wrong-prefix" || text == "predict-stale" || text == "zr-overrun" ||
         text == "zr-short-run" || text == "track-view-token-accepted" || text == "track-rate-off" ||
         text == "track-grant-ignored" || text == "track-no-release" ||
         text == "track-inject-no-release";
}

// W13b/W13r: the listener sabotages that code one /13 patch wrongly.
bool is_predict_sabotage(const std::string &kind) {
  return kind == "predict-stale" || kind == "zr-overrun" || kind == "zr-short-run";
}

Live g_live;

#if SCENEWIRE_DEV_PATHS
Perf g_perf;
#endif

PresentationState g_presentation;

// `presentation` receives W x H for presentation:<W>x<H> (decimal, 1..16384 each)
// and is left untouched otherwise.
bool parse_root_size_policy(const char *value, RootSizePolicy *out, int32_t presentation[2]) {
  if (value == nullptr || std::strcmp(value, "") == 0 || std::strcmp(value, "observe") == 0) {
    *out = RootSizePolicy::Observe;
    return true;
  }
  if (std::strcmp(value, "enforce-min-size") == 0) {
    *out = RootSizePolicy::EnforceMinSize;
    return true;
  }
  static const char kPrefix[] = "presentation:";
  if (std::strncmp(value, kPrefix, sizeof(kPrefix) - 1) == 0) {
    const char *p = value + sizeof(kPrefix) - 1;
    int64_t dims[2] = {0, 0};
    for (int i = 0; i < 2; ++i) {
      const char *start = p;
      while (*p >= '0' && *p <= '9') {
        dims[i] = dims[i] * 10 + (*p - '0');
        if (dims[i] > 16384) {
          return false;
        }
        ++p;
      }
      if (p == start || dims[i] < 1) {
        return false;
      }
      if (i == 0) {
        if (*p != 'x') {
          return false;
        }
        ++p;
      }
    }
    if (*p != '\0') {
      return false;
    }
    *out = RootSizePolicy::Presentation;
    presentation[0] = static_cast<int32_t>(dims[0]);
    presentation[1] = static_cast<int32_t>(dims[1]);
    return true;
  }
  return false;
}

State g_state;

bool g_frame_registered = true;

std::string env_string(const char *name) {
  const char *value = grc::rs::env(name);
  return value != nullptr ? std::string(value) : std::string();
}

// 32 random bytes as 64 lowercase hex characters, independent of
// rs2::generate_id()'s 16-byte session/stream ids, which are not
// secrets and need no particular length.
std::string generate_live_token() {
  unsigned char buf[32] = {};
  (void)rs::fill_random(buf, sizeof(buf));  // failure leaves the remaining bytes zero
  static const char *const hex = "0123456789abcdef";
  std::string out;
  out.reserve(sizeof(buf) * 2);
  for (unsigned char b : buf) {
    out.push_back(hex[(b >> 4) & 0xF]);
    out.push_back(hex[b & 0xF]);
  }
  return out;
}

std::unique_ptr<cap::Api> g_api;

std::thread::id g_api_main;

std::string g_api_fault;

ApiArmInfo g_api_arm;

ApiTeardown g_api_teardown;

std::string size_text(const int32_t size[2]) {
  return std::to_string(size[0]) + "x" + std::to_string(size[1]);
}

std::string rect_size_text(const rs2::Rect4 &rect) {
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%gx%g", static_cast<double>(rect[2]),
                static_cast<double>(rect[3]));
  return buffer;
}

std::string sabotage_text(const rs2::SabotageConfig &config) {
  if (config.kind == rs2::SabotageKind::None) {
    return "none";
  }
  std::string text = std::string(rs2::to_wire(config.kind)) + "@" + std::to_string(config.frame);
  if (config.kind == rs2::SabotageKind::OmitOp) {
    text += " op=" + config.op;
  }
  return text;
}

// A positive decimal environment value, or `fallback` when unset. False when
// set and malformed.
bool env_positive(const char *name, uint64_t fallback, uint64_t *out) {
  const char *value = rs::setting(name);
  if (value == nullptr || *value == '\0') {
    *out = fallback;
    return true;
  }
  const std::string text(value);
  if (text.size() > 15 || text.find_first_not_of("0123456789") != std::string::npos) {
    return false;
  }
  *out = std::stoull(text);
  return *out >= 1;
}

// A non-negative decimal environment value, or `fallback` when unset. False
// when set and malformed.
bool env_non_negative(const char *name, uint64_t fallback, uint64_t *out) {
  const char *value = rs::setting(name);
  if (value == nullptr || *value == '\0') {
    *out = fallback;
    return true;
  }
  const std::string text(value);
  if (text.size() > 15 || text.find_first_not_of("0123456789") != std::string::npos) {
    return false;
  }
  *out = std::stoull(text);
  return true;
}

// GRC_PUBLISH_FPS (D8, Q3c, G6r): "uncapped" (default, every frame callback that holds credit)
// or a decimal integer 1..240 fps, read at arm. Live connections only -- a Publisher file sink
// is never rate-limited by this.
bool parse_publish_fps(const char *value, uint64_t *period_ns, uint64_t *target_fps) {
  if (value == nullptr || *value == '\0' || std::string(value) == "uncapped") {
    *period_ns = 0;
    *target_fps = 0;
    return true;
  }
  const std::string text(value);
  if (text.size() > 3 || text.find_first_not_of("0123456789") != std::string::npos) {
    return false;
  }
  const uint64_t fps = std::stoull(text);
  if (fps < 1 || fps > 240) {
    return false;
  }
  *target_fps = fps;
  *period_ns = 1000000000ull / fps;
  return true;
}

// HC4a test knob: GRC_HC_SHADOW=1, read at stream start (the shadow oracle).
bool g_hc_shadow = false;

// HC4b: the first budget or serving shadow-oracle difference (GRC_HC_SHADOW=1).
std::string g_hc_shadow_budget;

SiblingPoolState g_siblings;

SinksEnd g_sinks_end;

LiveHold g_live_hold;

#if SCENEWIRE_DEV_PATHS
uint64_t g_detach_release_us = 0;

uint64_t g_detach_release_count = 0;
#endif

}  // namespace entry_impl

}  // namespace grc
