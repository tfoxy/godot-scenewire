// Capture settings shared by the file and live sinks.
//
// GRC_STREAM_VERSION accepts unset, empty or 24.
// GRC_ADOPT=arm adopts resources that already exist when capture arms.
// GRC_TEXTURE_DECODE=off skips host decoding of block-compressed textures. The default is engine.
// Float formats in GRC_RESOURCE_FORMATS let the host preserve floating-point texture payloads.

#ifndef GRC_RS_GATE8_POLICY_H
#define GRC_RS_GATE8_POLICY_H

#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

#include "rs2_snapshot.h"

namespace grc {
namespace rs {

struct Gate8Policy {
  bool adopt = false;               // GRC_ADOPT=arm
  bool decode_engine = false;       // GRC_TEXTURE_DECODE=engine or unset
  bool float_formats = false;       // GRC_RESOURCE_FORMATS names a float payload format
};

// VS2 (viewport-surfaces-design.md D3; render-stream-16.md "Session: viewports"), read at load:
//   GRC_VIEWPORTS          on | off, default on. off: the twenty `viewport` hooks are not planned
//                          and a /16 session says "viewports":"off".
//   GRC_VIEWPORT_SABOTAGE  empty | no-adjacency | no-node-route | wrong-order (test knobs, never on
//                          the wire): no-adjacency zeroes the hooks' adjacent viewport (hooks.cpp);
//                          the other two act in rs_adopt.cpp.
enum class ViewportSabotage : unsigned char { None, NoAdjacency, NoNodeRoute, WrongOrder };
struct ViewportsPolicy {
  bool on = true;
  ViewportSabotage sabotage = ViewportSabotage::None;
};
// Each may be null or empty. On a bad value returns false with *error naming the variable and its
// accepted values, and leaves *out default.
bool parse_viewports_policy(const char *viewports, const char *sabotage, ViewportsPolicy *out,
                            std::string *error);
const char *viewport_sabotage_name(ViewportSabotage sabotage);

// Null and empty GRC_RESOURCE_HINTS select On.
enum class ResourceHintMode { On, Off, Integrator };
bool parse_resource_hints(const char *value, ResourceHintMode *mode, std::string *error);

struct ResourceHintPaths {
  std::unordered_map<std::string, std::size_t> index;
  std::size_t dropped = 0;  // empty or non-res:// entries
};
// GRC_RESOURCE_HINT_PATHS. Indices are consecutive in first-occurrence order.
ResourceHintPaths parse_resource_hint_paths(const char *value);

// Validate the version before any capture hooks can be installed.
bool validate_stream_version(const char *value, std::string *error);

// Parses the four variables (each may be null). On a bad value returns false with *error naming
// the variable and its accepted values, and leaves *out default.
bool parse_gate8_policy(const char *stream_version, const char *adopt, const char *texture_decode,
                        const char *resource_formats, Gate8Policy *out, std::string *error);

// Dynamic mesh mode defaults to auto, frame retention to 4 and the byte limit to 65536.
// Null and empty values use these defaults. Invalid values leave *out default.
bool parse_mesh_dynamic_policy(const char *mode, const char *frames, const char *max_bytes,
                               rs2::MeshDynamicPolicy *out, std::string *error);

// True when a comma-separated GRC_RESOURCE_FORMATS value names a float payload format.
bool formats_name_float(const char *resource_formats);

// The sole live view subprotocol. Track subprotocols are configured separately.
std::vector<std::string> gate8_live_subprotocols();

}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_GATE8_POLICY_H
