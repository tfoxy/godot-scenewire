// Texture and non-root viewport resources and their wire values.
#ifndef GRC_RS2_SNAPSHOT_TEXTURE_H
#define GRC_RS2_SNAPSHOT_TEXTURE_H

#include "rs2_snapshot_wire.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace grc {
namespace rs2 {

inline constexpr const char *kPayloadSchema = "render-stream-texture/1";

// render-stream.md "Session record": resources.decode, the declared host texture-decode policy.
enum class TextureDecode : std::uint8_t { Off, Engine };
inline const char *to_wire(TextureDecode v) { return v == TextureDecode::Engine ? "engine" : "off"; }

// Viewport and Proxy are new at /16 (render-stream.md "Non-root viewports").
enum class TextureKind : std::uint8_t { Image, Placeholder, Canvas, Viewport, Proxy };
inline const char *to_wire(TextureKind v) {
  switch (v) {
  case TextureKind::Image: return "image";
  case TextureKind::Placeholder: return "placeholder";
  case TextureKind::Canvas: return "canvas";
  case TextureKind::Viewport: return "viewport";
  case TextureKind::Proxy: return "proxy";
  }
  return "image";
}

enum class TextureStatus : std::uint8_t { Ok, Unsupported, Freed };
inline const char *to_wire(TextureStatus v) {
  switch (v) {
  case TextureStatus::Ok: return "ok";
  case TextureStatus::Unsupported: return "unsupported";
  case TextureStatus::Freed: return "freed";
  }
  return "ok";
}

enum class TextureReason : std::uint8_t {
  UnsupportedFormat,
  PayloadTooLarge,
  PayloadUnavailable,
  UpdateShapeMismatch,
  LayeredUpdate,
  UnknownTexture,
  CanvasTextureChannel,
  DeliveryPending,  // new at /9: the async worker path had no hash yet
  ProxyUnresolved,  // new at /16: an unsupported proxy texture
};
inline const char *to_wire(TextureReason v) {
  switch (v) {
  case TextureReason::UnsupportedFormat: return "unsupported-format";
  case TextureReason::PayloadTooLarge: return "payload-too-large";
  case TextureReason::PayloadUnavailable: return "payload-unavailable";
  case TextureReason::UpdateShapeMismatch: return "update-shape-mismatch";
  case TextureReason::LayeredUpdate: return "layered-update";
  case TextureReason::UnknownTexture: return "unknown-texture";
  case TextureReason::CanvasTextureChannel: return "canvas-texture-channel";
  case TextureReason::DeliveryPending: return "delivery-pending";
  case TextureReason::ProxyUnresolved: return "proxy-unresolved";
  }
  return "unsupported-format";
}

// new at /9 (render-stream.md "Textures and variants"), in wire order.
enum class VariantEncoding : std::uint8_t { Block, Uastc, Etc1s, Astc, Astc4096 };
inline const char *to_wire(VariantEncoding v) {
  switch (v) {
  case VariantEncoding::Block: return "block";
  case VariantEncoding::Uastc: return "uastc";
  case VariantEncoding::Etc1s: return "etc1s";
  case VariantEncoding::Astc: return "astc";
  case VariantEncoding::Astc4096: return "astc4096";
  }
  return "block";
}
// The encodings only a session of mode `astc` lists: the full image and the one reduced to 4096.
inline bool is_astc(VariantEncoding v) {
  return v == VariantEncoding::Astc || v == VariantEncoding::Astc4096;
}

// A canvas texture's own state (render-stream.md "Textures and variants", G2d); null ("has_canvas = false")
// for `image` and `placeholder` kinds.
struct CanvasTextureInfo {
  bool has_diffuse = false;
  std::uint32_t diffuse = 0;
  Filter filter = Filter::Default;
  Repeat repeat = Repeat::Default;
  // canvas2d (render-stream.md "Canvas texture maps"): true under the grant, where the entry's
  // `canvas` object also carries the two maps and the shading. A map is a texture id, 0 for null.
  bool has_maps = false;
  std::uint32_t normal = 0;
  std::uint32_t specular = 0;
  // Specular red, green, blue and shininess, each finite. Godot's own defaults.
  std::array<float, 4> shading = {1.0f, 1.0f, 1.0f, 1.0f};
};

// One texture-table entry (render-stream.md "Textures and variants"). Field meaning by kind/status is the
// field table there; this struct can represent any legal combination, and an illegal one too
// (for building invalid golden vectors), since it performs no validation itself.
// new at /9 (render-stream.md "Textures and variants"): one alternative payload of an ok image
// texture. The base entry stays the `decoded` variant.
struct TextureVariant {
  VariantEncoding encoding = VariantEncoding::Block;
  std::string hash;  // 64 lowercase hex
  std::uint64_t payload_bytes = 0;
  bool has_format = false;  // block, astc and astc4096
  std::string format;
  bool has_params = false;  // generated variants (uastc, etc1s, astc, astc4096)
  std::string params;       // the params_id
  std::string opacity_hash;  // empty when no map was computed (never on etc1s)
  std::uint64_t opacity_payload_bytes = 0;
};

struct TextureEntry {
  std::uint32_t id = 0;
  // new at /8: origin is "created" below /8; adopted_content
  // is non-None exactly when origin is Adopted.
  Origin origin = Origin::Created;
  AdoptedContent adopted_content = AdoptedContent::None;
  TextureKind kind = TextureKind::Image;
  TextureStatus status = TextureStatus::Ok;
  bool has_reason = false;
  TextureReason reason = TextureReason::UnsupportedFormat;
  bool has_target = false;  // new at /16: a proxy's `target` is non-null (fits the padding here)
  std::uint64_t version = 1;
  bool has_hash = false;  // false -> "hash": null
  std::string hash;       // 64 lowercase hex
  bool has_format = false;  // false -> "format": null
  std::string format;
  // new at /8: the format a host decode started from; null otherwise.
  bool has_source_format = false;
  std::string source_format;
  std::int32_t width = 0;
  std::int32_t height = 0;
  bool mipmaps = false;
  // The names in `pending` (render-stream.md "Textures and variants"): the ASTC variants the host is
  // preparing and has not listed yet. Only on an ok image of a live session of mode `astc`, and
  // `astc4096` only with a side over 4096.
  bool pending_astc = false;
  bool pending_astc4096 = false;
  // new at /15 (render-stream.md "Textures and variants"): the logical size Godot draws an `ok` image
  // at, set only when it differs from (width, height); 0 x 0 when absent. Written only by a /15
  // mirror, so every earlier entry keeps it absent. (Fits the padding after `mipmaps`.)
  std::uint16_t size_override_w = 0;
  std::uint16_t size_override_h = 0;
  std::uint64_t payload_bytes = 0;
  // new at /9: sorted by encoding (block, uastc, etc1s, astc, astc4096), at most one each; empty below /9.
  std::vector<TextureVariant> variants;
  bool has_canvas = false;  // false -> "canvas": null
  CanvasTextureInfo canvas;
  // new at /16 (render-stream.md "Non-root viewports"): `viewport` kind's viewport id, written as
  // "viewport" right after variants; a freed entry keeps its last value.
  std::uint32_t viewport = 0;
  // `proxy` kind's target, written as "target" in the same place (null when `has_target` is false,
  // an unresolved proxy); a freed entry keeps its last value. The two kind keys never co-occur.
  std::uint32_t target = 0;
};

// render-stream.md "Session record".
enum class ViewportsMode : std::uint8_t { On, Off, Unavailable };
inline const char *to_wire(ViewportsMode v) {
  switch (v) {
  case ViewportsMode::On: return "on";
  case ViewportsMode::Off: return "off";
  case ViewportsMode::Unavailable: return "unavailable";
  }
  return "off";
}

enum class ViewportUpdate : std::uint8_t { Disabled, Once, WhenVisible, WhenParentVisible, Always };
enum class ViewportClear : std::uint8_t { Always, Never, NextFrame };
inline const char *to_wire(ViewportUpdate v) {
  switch (v) {
  case ViewportUpdate::Disabled: return "disabled";
  case ViewportUpdate::Once: return "once";
  case ViewportUpdate::WhenVisible: return "when_visible";
  case ViewportUpdate::WhenParentVisible: return "when_parent_visible";
  case ViewportUpdate::Always: return "always";
  }
  return "disabled";
}
inline const char *to_wire(ViewportClear v) {
  switch (v) {
  case ViewportClear::Always: return "always";
  case ViewportClear::Never: return "never";
  case ViewportClear::NextFrame: return "next_frame";
  }
  return "always";
}

// One `canvases` row of a viewport entry: [canvas id, layer, sublayer] plus that canvas's
// transform on this viewport (its six floats in `viewport_f32`).
struct ViewportCanvasRow {
  std::uint32_t canvas = 0;
  std::int32_t layer = 0;
  std::int32_t sublayer = 0;
  Xform xform = kIdentityXform;
};

// One viewport-table entry. Performs no validation (it can represent invalid vectors too). `f`
// is not stored: the codec assigns it as the running float count, as every `f` since /10.
struct ViewportEntry {
  std::uint32_t id = 0;
  Origin origin = Origin::Created;  // Created or Adopted; RootQuery is never written
  bool has_parent = false;          // false -> "parent": null
  std::uint32_t parent = 0;         // 0 is the root viewport
  bool active = false;
  std::uint64_t active_seq = 0;
  std::int32_t size_w = 0;
  std::int32_t size_h = 0;
  bool transparent = false;
  ViewportUpdate update = ViewportUpdate::Disabled;
  std::uint64_t once_seq = 0;
  ViewportClear clear = ViewportClear::Always;
  std::uint64_t clear_seq = 0;
  bool disable_2d = false;
  bool renders_3d = false;
  bool hdr_2d = false;
  std::uint8_t msaa_2d = 0;  // 0..3
  std::uint32_t canvas_cull_mask = 0xFFFFFFFFu;
  Filter default_texture_filter = Filter::Nearest;  // never Default on the wire
  Repeat default_texture_repeat = Repeat::Disabled;
  bool snap_2d_transforms = false;
  bool snap_2d_vertices = false;
  std::vector<ViewportCanvasRow> canvases;  // strictly ascending by canvas id
  Xform global_xform = kIdentityXform;      // the viewport's global canvas transform
};

}  // namespace rs2
}  // namespace grc

#endif  // GRC_RS2_SNAPSHOT_TEXTURE_H
