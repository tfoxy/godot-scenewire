// Common render-stream/24 wire values used across capture records.
#ifndef GRC_RS2_SNAPSHOT_WIRE_H
#define GRC_RS2_SNAPSHOT_WIRE_H

#include <array>
#include <cstdint>

namespace grc {
namespace rs2 {

inline constexpr const char *kPublication = "snapshot-or-patch";

inline constexpr std::array<std::uint8_t, 8> kMagicV24 = {0x47, 0x52, 0x53, 0x4F, 0x0D, 0x0A, 0x1A, 0x0A};
inline constexpr const char *kProtocolV24 = "render-stream/24";

enum class ProtocolVersion : std::uint8_t { V24 };

inline constexpr std::uint64_t kMaxJsonInteger = 9007199254740991ULL;

inline constexpr std::uint32_t kRootCanvasId = 1;

using Xform = std::array<float, 6>;  // x.x, x.y, y.x, y.y, origin.x, origin.y (Transform2D columns)
using Color4 = std::array<float, 4>; // r, g, b, a
using Rect4 = std::array<float, 4>;  // position.x, position.y, size.x, size.y

inline constexpr Xform kIdentityXform = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
inline constexpr Color4 kWhite = {1.0f, 1.0f, 1.0f, 1.0f};
inline constexpr Rect4 kZeroRect = {0.0f, 0.0f, 0.0f, 0.0f};

enum class Origin : std::uint8_t { Created, RootQuery, Adopted };
inline const char *to_wire(Origin v) {
  switch (v) {
  case Origin::Created: return "created";
  case Origin::RootQuery: return "root-query";
  case Origin::Adopted: return "adopted";
  }
  return "created";
}

// where an adopted texture's or mesh's content came from.
// None encodes as null (a created entry).
enum class AdoptedContent : std::uint8_t { None, Current, Creation };

// RenderingServer.CanvasItemTextureFilter / CanvasItemTextureRepeat order (servers/rendering_
// server.h:925-942), used both for an item's own fields and the transaction-level defaults.
enum class Filter : std::uint8_t {
  Default, Nearest, Linear, NearestMipmaps, LinearMipmaps, NearestMipmapsAnisotropic,
  LinearMipmapsAnisotropic,
};
inline const char *to_wire(Filter v) {
  switch (v) {
  case Filter::Default: return "default";
  case Filter::Nearest: return "nearest";
  case Filter::Linear: return "linear";
  case Filter::NearestMipmaps: return "nearest_mipmaps";
  case Filter::LinearMipmaps: return "linear_mipmaps";
  case Filter::NearestMipmapsAnisotropic: return "nearest_mipmaps_anisotropic";
  case Filter::LinearMipmapsAnisotropic: return "linear_mipmaps_anisotropic";
  }
  return "default";
}

enum class Repeat : std::uint8_t { Default, Disabled, Enabled, Mirror };
inline const char *to_wire(Repeat v) {
  switch (v) {
  case Repeat::Default: return "default";
  case Repeat::Disabled: return "disabled";
  case Repeat::Enabled: return "enabled";
  case Repeat::Mirror: return "mirror";
  }
  return "default";
}

}  // namespace rs2
}  // namespace grc

#endif  // GRC_RS2_SNAPSHOT_WIRE_H
