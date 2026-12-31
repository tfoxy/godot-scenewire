#include "rs_gate8_policy.h"
#include "rs_dev_paths.h"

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
    // JSON's exact integers (canonical JSON): at most 2^53 - 1.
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

bool validate_stream_version(const char *value, std::string *error) {
  if (value == nullptr || *value == '\0' || std::strcmp(value, "24") == 0) {
    return true;
  }
  *error = std::string("invalid GRC_STREAM_VERSION=") + value +
           " (render-stream/24 is the only version; leave it unset or set 24)";
  return false;
}

bool parse_gate8_policy(const char *stream_version, const char *adopt, const char *texture_decode,
                        const char *resource_formats, Gate8Policy *out, std::string *error) {
  *out = Gate8Policy();
  Gate8Policy parsed;
  const auto present = [](const char *value) { return value != nullptr && *value != '\0'; };
  if (!validate_stream_version(stream_version, error)) {
    return false;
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
    const std::string text(texture_decode);
    if (text == "engine") {
      parsed.decode_engine = true;
    } else if (text != "off") {
      *error = "invalid GRC_TEXTURE_DECODE=" + text + " (expected off or engine)";
      return false;
    }
  } else {
    parsed.decode_engine = true;
  }
  parsed.float_formats = !present(resource_formats) || formats_name_float(resource_formats);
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
#if SCENEWIRE_DEV_PATHS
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
#else
  (void)sabotage;  // release builds read no sabotage switch (GRC_TEST_SWITCH): always unset
#endif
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

std::vector<std::string> gate8_live_subprotocols() {
  return {rs2::kSubprotocolV24};
}

}  // namespace rs
}  // namespace grc
