#include "rs_gate8_policy.h"

#include <cstdint>
#include <cstring>
#include <string_view>

#include "rs_live.h"

namespace grc {
namespace rs {

namespace {

bool is_float_format_name(const std::string &name) {
  static const char *const kNames[] = {"RF", "RGF", "RGBF", "RGBAF", "RH", "RGH", "RGBH", "RGBAH"};
  for (const char *candidate : kNames) {
    if (name == candidate) {
      return true;
    }
  }
  return false;
}

}  // namespace

bool sabotage_needs_v8(rs2::SabotageKind kind) {
  switch (kind) {
    case rs2::SabotageKind::AdoptSkipState:
    case rs2::SabotageKind::AdoptNoRedraw:
    case rs2::SabotageKind::AdoptSkipLayers:
    case rs2::SabotageKind::PerturbDecode:
    case rs2::SabotageKind::SizeBeforeAdopt:
    case rs2::SabotageKind::AdoptRawShaderCode:
    case rs2::SabotageKind::AdoptSkipParams:
      return true;
    default:
      return false;
  }
}

bool sabotage_needs_v12(rs2::SabotageKind kind) {
  return kind == rs2::SabotageKind::PerturbSeed || kind == rs2::SabotageKind::DropRestart ||
         kind == rs2::SabotageKind::FreezeDropEvents ||
         kind == rs2::SabotageKind::FreezeSendPositions;
}

HookVersionPlan hook_version_plan(const char *stream_version) {
  HookVersionPlan plan;
  if (stream_version == nullptr || stream_version[0] == '\0') return plan;
  int version = 0;
  for (const char *c = stream_version; *c != '\0'; ++c) {
    if (*c < '0' || *c > '9' || version > 1000) return plan;
    version = version * 10 + (*c - '0');
  }
  plan.backbuffer = version >= 10;
  plan.multimesh = version >= 11;
  plan.particles = version >= 12;
  plan.size_override = version >= 15;
  return plan;
}

bool sabotage_needs_v11(rs2::SabotageKind kind) {
  return kind == rs2::SabotageKind::CvChurn || kind == rs2::SabotageKind::StaleDynamic ||
         kind == rs2::SabotageKind::KeepCarried || kind == rs2::SabotageKind::PerturbInstance ||
         kind == rs2::SabotageKind::StaleBuffer;
}

bool parse_mesh_dynamic_policy(const char *mode, const char *frames, const char *max_bytes,
                               rs2::MeshDynamicPolicy *out, std::string *error) {
  *out = rs2::MeshDynamicPolicy();
  rs2::MeshDynamicPolicy parsed;
  const auto present = [](const char *value) { return value != nullptr && *value != '\0'; };
  // A plain decimal integer (no sign, no spaces), within [lo, hi].
  const auto integer = [](const char *text, std::uint64_t lo, std::uint64_t hi, std::uint64_t *v) {
    std::uint64_t n = 0;
    std::size_t digits = 0;
    for (const char *p = text; *p != '\0'; ++p) {
      if (*p < '0' || *p > '9' || digits >= 19) {
        return false;
      }
      n = n * 10 + static_cast<std::uint64_t>(*p - '0');
      ++digits;
    }
    if (digits == 0 || n < lo || n > hi) {
      return false;
    }
    *v = n;
    return true;
  };
  if (present(mode)) {
    const std::string text(mode);
    if (text == "auto") {
      parsed.mode = rs2::MeshDynamicMode::Auto;
    } else if (text == "off") {
      parsed.mode = rs2::MeshDynamicMode::Off;
    } else if (text == "all") {
      parsed.mode = rs2::MeshDynamicMode::All;
    } else {
      *error = "invalid GRC_MESH_DYNAMIC=" + text + " (expected auto, off or all)";
      return false;
    }
  }
  std::uint64_t v = 0;
  if (present(frames)) {
    if (!integer(frames, 1, 60, &v)) {
      *error = std::string("invalid GRC_MESH_DYNAMIC_FRAMES=") + frames + " (expected 1..60)";
      return false;
    }
    parsed.frames = static_cast<std::int32_t>(v);
  }
  if (present(max_bytes)) {
    // JSON's exact integers (canonical JSON, render-stream-0.md): at most 2^53 - 1.
    if (!integer(max_bytes, 0, (std::uint64_t{1} << 53) - 1, &v)) {
      *error = std::string("invalid GRC_MESH_DYNAMIC_MAX_BYTES=") + max_bytes +
               " (expected an integer >= 0)";
      return false;
    }
    parsed.max_bytes = v;
  }
  *out = parsed;
  return true;
}

bool formats_name_float(const char *resource_formats) {
  if (resource_formats == nullptr) {
    return false;
  }
  const std::string text(resource_formats);
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t comma = text.find(',', start);
    const std::string name =
        text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
    if (is_float_format_name(name)) {
      return true;
    }
    if (comma == std::string::npos) {
      break;
    }
    start = comma + 1;
  }
  return false;
}

bool parse_gate8_policy(const char *stream_version, const char *adopt, const char *texture_decode,
                        const char *resource_formats, Gate8Policy *out, std::string *error) {
  *out = Gate8Policy();
  Gate8Policy parsed;
  const auto present = [](const char *value) { return value != nullptr && *value != '\0'; };
  if (present(stream_version)) {
    const std::string text(stream_version);
    if (text == "6") {
      parsed.file_version = rs2::ProtocolVersion::V6;
    } else if (text == "8") {
      parsed.file_version = rs2::ProtocolVersion::V8;
    } else if (text == "9") {
      parsed.file_version = rs2::ProtocolVersion::V9;
    } else if (text == "10") {
      parsed.file_version = rs2::ProtocolVersion::V10;
    } else if (text == "11") {
      parsed.file_version = rs2::ProtocolVersion::V11;
    } else if (text == "12") {
      parsed.file_version = rs2::ProtocolVersion::V12;
    } else if (text == "13") {
      parsed.file_version = rs2::ProtocolVersion::V13;  // W13b (render-stream-13.md)
    } else if (text == "14") {
      parsed.file_version = rs2::ProtocolVersion::V14;  // ID3 (render-stream-14.md)
    } else if (text == "15") {
      parsed.file_version = rs2::ProtocolVersion::V15;  // render-stream-15.md
    } else if (text == "17") {
      parsed.file_version = rs2::ProtocolVersion::V17;
    } else if (text == "16") {
      parsed.file_version = rs2::ProtocolVersion::V16;  // render-stream-16.md
    } else if (text == "24") {
      parsed.file_version = rs2::ProtocolVersion::V24;
    } else if (text == "23") {
      parsed.file_version = rs2::ProtocolVersion::V23;
    } else if (text == "22") {
      parsed.file_version = rs2::ProtocolVersion::V22;
    } else if (text == "21") {
      parsed.file_version = rs2::ProtocolVersion::V21;
    } else if (text == "20") {
      parsed.file_version = rs2::ProtocolVersion::V20;
    } else if (text == "19") {
      parsed.file_version = rs2::ProtocolVersion::V19;
    } else if (text == "18") {
      parsed.file_version = rs2::ProtocolVersion::V18;
    } else {
      *error = "invalid GRC_STREAM_VERSION=" + text +
               " (expected 6, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23 or 24)";
      return false;
    }
    parsed.stream_version_set = true;
  }
  if (present(adopt)) {
    const std::string text(adopt);
    if (text == "arm") {
      parsed.adopt = true;
    } else if (text != "off") {
      *error = "invalid GRC_ADOPT=" + text + " (expected off or arm)";
      return false;
    }
  }
  if (present(texture_decode)) {
    parsed.decode_set = true;
    const std::string text(texture_decode);
    if (text == "engine") {
      parsed.decode_engine = true;
    } else if (text != "off") {
      *error = "invalid GRC_TEXTURE_DECODE=" + text + " (expected off or engine)";
      return false;
    }
  }
  parsed.float_formats = formats_name_float(resource_formats);
  // TDE (F3): an unset GRC_TEXTURE_DECODE is `engine` wherever the stream speaks /8 already, so
  // the passthrough default (TDP) acts. A plain /6 stream carries no decode fields, so it stays off.
  parsed.apply_decode_default();
  *out = parsed;
  return true;
}

bool parse_viewports_policy(const char *viewports, const char *sabotage, ViewportsPolicy *out,
                            std::string *error) {
  *out = ViewportsPolicy();
  ViewportsPolicy parsed;
  if (viewports != nullptr && *viewports != '\0') {
    const std::string text(viewports);
    if (text == "off") {
      parsed.on = false;
    } else if (text != "on") {
      *error = "invalid GRC_VIEWPORTS=" + text + " (expected on or off)";
      return false;
    }
  }
  if (sabotage != nullptr && *sabotage != '\0') {
    const std::string text(sabotage);
    if (text == "no-adjacency") {
      parsed.sabotage = ViewportSabotage::NoAdjacency;
    } else if (text == "no-node-route") {
      parsed.sabotage = ViewportSabotage::NoNodeRoute;
    } else if (text == "wrong-order") {
      parsed.sabotage = ViewportSabotage::WrongOrder;
    } else {
      *error = "invalid GRC_VIEWPORT_SABOTAGE=" + text +
               " (expected no-adjacency, no-node-route or wrong-order)";
      return false;
    }
  }
  *out = parsed;
  return true;
}

const char *viewport_sabotage_name(ViewportSabotage sabotage) {
  switch (sabotage) {
    case ViewportSabotage::NoAdjacency: return "no-adjacency";
    case ViewportSabotage::NoNodeRoute: return "no-node-route";
    case ViewportSabotage::WrongOrder: return "wrong-order";
    case ViewportSabotage::None: break;
  }
  return "none";
}

bool parse_resource_hints(const char *value, ResourceHintMode *mode, std::string *error) {
  *mode = ResourceHintMode::On;
  if (value == nullptr || *value == '\0') {
    return true;
  }
  const std::string text(value);
  if (text == "off") {
    *mode = ResourceHintMode::Off;
  } else if (text == "integrator") {
    *mode = ResourceHintMode::Integrator;
  } else if (text != "on") {
    *error = "invalid GRC_RESOURCE_HINTS=" + text + " (expected on, off or integrator)";
    return false;
  }
  return true;
}

ResourceHintPaths parse_resource_hint_paths(const char *value) {
  ResourceHintPaths paths;
  if (value == nullptr) return paths;
  const std::string_view text(value);
  constexpr std::string_view whitespace = " \t\r\n\f\v";
  for (std::size_t start = 0;;) {
    const std::size_t comma = text.find(',', start);
    const auto entry = text.substr(start, comma - start);
    const std::size_t first = entry.find_first_not_of(whitespace);
    const auto path = first == std::string_view::npos
                          ? std::string_view()
                          : entry.substr(first, entry.find_last_not_of(whitespace) - first + 1);
    if (path.substr(0, 6) == "res://") {
      paths.index.try_emplace(std::string(path), paths.index.size());
    } else {
      ++paths.dropped;
    }
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  return paths;
}

bool gate8_policy_allows(const Gate8Policy &policy, bool files, std::string *error) {
  if (!files || !policy.any() || rs2::is_v8_or_later(policy.file_version)) {
    return true;
  }
  std::string which;
  const auto add = [&which](const char *name) {
    which += which.empty() ? "" : ", ";
    which += name;
  };
  if (policy.adopt) {
    add("GRC_ADOPT=arm");
  }
  if (policy.decode_engine) {
    add("GRC_TEXTURE_DECODE=engine");
  }
  if (policy.float_formats) {
    add("a float format in GRC_RESOURCE_FORMATS");
  }
  if (policy.v8_sabotage) {
    add("a render-stream/8 GRC_SABOTAGE kind");
  }
  *error = "policy-needs-v8: " + which +
           " needs a render-stream/8 file sink (set GRC_STREAM_VERSION=8)";
  return false;
}

std::vector<std::string> gate8_live_subprotocols(const Gate8Policy &policy) {
  // TDE: the decode default is not a policy (`any()`), so it leaves the offer alone. The codec drops
  // `source_format` below /8 and R8/RG8 are legal payload formats at /6, so an older client reads a
  // default-decoded texture as a plain one.
  const bool narrow = policy.any();
  if (policy.file_version == rs2::ProtocolVersion::V24) {
    return {rs2::kSubprotocolV24, rs2::kSubprotocolV23, rs2::kSubprotocolV22,
            rs2::kSubprotocolV21, rs2::kSubprotocolV20, rs2::kSubprotocolV19,
            rs2::kSubprotocolV18, rs2::kSubprotocolV17, rs2::kSubprotocolV16};
  }
  if (policy.file_version == rs2::ProtocolVersion::V23) {
    return {rs2::kSubprotocolV23, rs2::kSubprotocolV22, rs2::kSubprotocolV21,
            rs2::kSubprotocolV20, rs2::kSubprotocolV19, rs2::kSubprotocolV18,
            rs2::kSubprotocolV17, rs2::kSubprotocolV16};
  }
  if (policy.file_version == rs2::ProtocolVersion::V22) {
    return {rs2::kSubprotocolV22, rs2::kSubprotocolV21, rs2::kSubprotocolV20,
            rs2::kSubprotocolV19, rs2::kSubprotocolV18, rs2::kSubprotocolV17, rs2::kSubprotocolV16};
  }
  if (policy.file_version == rs2::ProtocolVersion::V21) {
    return {rs2::kSubprotocolV21, rs2::kSubprotocolV20, rs2::kSubprotocolV19, rs2::kSubprotocolV18,
            rs2::kSubprotocolV17, rs2::kSubprotocolV16};
  }
  if (policy.file_version == rs2::ProtocolVersion::V20) {
    return {rs2::kSubprotocolV20, rs2::kSubprotocolV19, rs2::kSubprotocolV18,
            rs2::kSubprotocolV17, rs2::kSubprotocolV16};
  }
  if (policy.file_version == rs2::ProtocolVersion::V19) {
    return {rs2::kSubprotocolV19, rs2::kSubprotocolV18, rs2::kSubprotocolV17, rs2::kSubprotocolV16};
  }
  if (policy.file_version == rs2::ProtocolVersion::V18) {
    return {rs2::kSubprotocolV18, rs2::kSubprotocolV17, rs2::kSubprotocolV16};
  }
  if (policy.file_version == rs2::ProtocolVersion::V17) {
    return {rs2::kSubprotocolV17, rs2::kSubprotocolV16};
  }
  if (policy.file_version == rs2::ProtocolVersion::V16) {
    // render-stream-16.md "Who speaks /16": only .16, whatever the policy; no /13 list follows
    // and the host's .14 insertion (entry.cpp) never applies.
    return {rs2::kSubprotocolV16};
  }
  if (policy.file_version == rs2::ProtocolVersion::V15) {
    // render-stream-15.md "Who speaks /15": .15 first, then /13's list. The host adds .14 after
    // .15 under an item_meta v2 grant (entry.cpp), as it does at /13.
    std::vector<std::string> out = {rs2::kSubprotocolV15};
    Gate8Policy v13 = policy;
    v13.file_version = rs2::ProtocolVersion::V13;
    for (std::string &name : gate8_live_subprotocols(v13)) {
      out.push_back(std::move(name));
    }
    return out;
  }
  if (policy.file_version == rs2::ProtocolVersion::V14) {
    // ID3 (render-stream-14.md): a /14 file sink's listener offers .14 first, then /13's list.
    std::vector<std::string> out = {rs2::kSubprotocolV14};
    Gate8Policy v13 = policy;
    v13.file_version = rs2::ProtocolVersion::V13;
    for (std::string &name : gate8_live_subprotocols(v13)) {
      out.push_back(std::move(name));
    }
    return out;
  }
  if (policy.file_version == rs2::ProtocolVersion::V13) {
    // W13b (render-stream-13.md "As built (W13b)"): .13 first, then /12's list.
    if (narrow) {
      return {rs2::kSubprotocolV13, rs2::kSubprotocolV12, rs2::kSubprotocolV11,
              rs2::kSubprotocolV10, rs2::kSubprotocolV9,  rs2::kSubprotocolV8};
    }
    return {rs2::kSubprotocolV13, rs2::kSubprotocolV12, rs2::kSubprotocolV11,
            rs2::kSubprotocolV10, rs2::kSubprotocolV9,  rs2::kSubprotocolV8,
            rs2::kSubprotocolV7,  "render-stream.6"};
  }
  if (policy.file_version == rs2::ProtocolVersion::V12) {
    // render-stream-12.md "Opt-in and version policy": .12 first, then /11's list.
    if (narrow) {
      return {rs2::kSubprotocolV12, rs2::kSubprotocolV11, rs2::kSubprotocolV10,
              rs2::kSubprotocolV9, rs2::kSubprotocolV8};
    }
    return {rs2::kSubprotocolV12, rs2::kSubprotocolV11, rs2::kSubprotocolV10, rs2::kSubprotocolV9,
            rs2::kSubprotocolV8,  rs2::kSubprotocolV7,  "render-stream.6"};
  }
  if (policy.file_version == rs2::ProtocolVersion::V11) {
    // render-stream-11.md "Opt-in and version policy": .11 first, then /10's list.
    if (narrow) {
      return {rs2::kSubprotocolV11, rs2::kSubprotocolV10, rs2::kSubprotocolV9,
              rs2::kSubprotocolV8};
    }
    return {rs2::kSubprotocolV11, rs2::kSubprotocolV10, rs2::kSubprotocolV9, rs2::kSubprotocolV8,
            rs2::kSubprotocolV7,  "render-stream.6"};
  }
  if (policy.file_version == rs2::ProtocolVersion::V10) {
    // render-stream-10.md "Live transport".
    if (narrow) {
      return {rs2::kSubprotocolV10, rs2::kSubprotocolV9, rs2::kSubprotocolV8};
    }
    return {rs2::kSubprotocolV10, rs2::kSubprotocolV9, rs2::kSubprotocolV8, rs2::kSubprotocolV7,
            "render-stream.6"};
  }
  if (policy.file_version == rs2::ProtocolVersion::V9) {
    if (narrow) {
      return {rs2::kSubprotocolV9, rs2::kSubprotocolV8};
    }
    return {rs2::kSubprotocolV9, rs2::kSubprotocolV8, rs2::kSubprotocolV7, "render-stream.6"};
  }
  if (narrow) {
    return {rs2::kSubprotocolV8};
  }
  if (policy.file_version == rs2::ProtocolVersion::V8) {
    return {rs2::kSubprotocolV8, rs2::kSubprotocolV7, "render-stream.6"};
  }
  return {rs2::kSubprotocolV7, "render-stream.6", rs2::kSubprotocolV8};
}

}  // namespace rs
}  // namespace grc
