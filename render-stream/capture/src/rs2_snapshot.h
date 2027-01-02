// Capture-side state and records for render-stream/24 (render-stream/protocol/render-stream.md).
// The mirror builds a Snapshot for each frame. rs2_diff turns it into
// a full or patch Transaction, and rs2_codec encodes the wire records. ResourceRecord
// carries payload bytes produced by the resource codecs, such as rs_texture_payload.
//
// This header also exposes the storage, common wire values, canvas state and resource
// types defined in the rs2_snapshot_*.h headers below.
#ifndef GRC_RS2_SNAPSHOT_H
#define GRC_RS2_SNAPSHOT_H

#include <algorithm>
#include <array>
#include <optional>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "rs2_snapshot_canvas.h"
#include "rs2_snapshot_material.h"
#include "rs2_snapshot_mesh.h"
#include "rs2_snapshot_storage.h"
#include "rs2_snapshot_texture.h"
#include "rs2_snapshot_wire.h"

namespace grc {
namespace rs2 {

// Session record and its values.

enum class Transport : std::uint8_t { File, Websocket };
inline const char *to_wire(Transport v) { return v == Transport::File ? "file" : "websocket"; }

enum class Encoding : std::uint8_t { Full, Patch };
inline const char *to_wire(Encoding v) { return v == Encoding::Full ? "full" : "patch"; }

enum class StretchMode : std::uint8_t { Disabled, CanvasItems, Viewport };
inline const char *to_wire(StretchMode v) {
  switch (v) {
  case StretchMode::Disabled: return "disabled";
  case StretchMode::CanvasItems: return "canvas_items";
  case StretchMode::Viewport: return "viewport";
  }
  return "disabled";
}

enum class StretchAspect : std::uint8_t { Ignore, Keep, KeepWidth, KeepHeight, Expand };
inline const char *to_wire(StretchAspect v) {
  switch (v) {
  case StretchAspect::Ignore: return "ignore";
  case StretchAspect::Keep: return "keep";
  case StretchAspect::KeepWidth: return "keep_width";
  case StretchAspect::KeepHeight: return "keep_height";
  case StretchAspect::Expand: return "expand";
  }
  return "ignore";
}

enum class ScaleMode : std::uint8_t { Fractional, Integer };
inline const char *to_wire(ScaleMode v) { return v == ScaleMode::Fractional ? "fractional" : "integer"; }

// Presentation: new at /6: `GRC_ROOT_SIZE=presentation:<W>x<H>`.
enum class RootSizePolicy : std::uint8_t { Observe, EnforceMinSize, Presentation };
inline const char *to_wire(RootSizePolicy v) {
  switch (v) {
  case RootSizePolicy::Observe: return "observe";
  case RootSizePolicy::EnforceMinSize: return "enforce-min-size";
  case RootSizePolicy::Presentation: return "presentation";
  }
  return "observe";
}

enum class HostSizeStatus : std::uint8_t { Match, DegenerateVisible, DegenerateWindow };
inline const char *to_wire(HostSizeStatus v) {
  switch (v) {
  case HostSizeStatus::Match: return "match";
  case HostSizeStatus::DegenerateVisible: return "degenerate-visible";
  case HostSizeStatus::DegenerateWindow: return "degenerate-window";
  }
  return "match";
}

// What the mirror does with a canvas or item RID it never saw
// created. Strict (the default) is gate 0's sticky `pre-existing-object` capture failure; Skip is
// the opt-in diagnostic mode (GRC_UNKNOWN_ITEM=skip) that withholds the affected subtrees instead.
enum class UnknownItemPolicy : std::uint8_t { Strict, Skip };

enum class Delivery : std::uint8_t { OutOfBand, Inline, Mixed };
inline const char *to_wire(Delivery v) {
  switch (v) {
  case Delivery::OutOfBand: return "out-of-band";
  case Delivery::Inline: return "inline";
  case Delivery::Mixed: return "mixed";
  }
  return "out-of-band";
}

enum class Fetch : std::uint8_t { Http, Directory, None };
inline const char *to_wire(Fetch v) {
  switch (v) {
  case Fetch::Http: return "http";
  case Fetch::Directory: return "directory";
  case Fetch::None: return "none";
  }
  return "none";
}

enum class Auth : std::uint8_t { None, Bearer };
inline const char *to_wire(Auth v) { return v == Auth::Bearer ? "bearer" : "none"; }

// The session's declared live-publication rate control: `GRC_PUBLISH_FPS=uncapped|<1..240>`. A
// `file` stream is always EveryFrame/null.
enum class PublicationMode : std::uint8_t { EveryFrame, Rate };
inline const char *to_wire(PublicationMode v) {
  return v == PublicationMode::EveryFrame ? "every-frame" : "rate";
}

enum class SabotageKind : std::uint8_t {
  None,
  FreezeFrame,
  OmitUpdate,
  PerturbTransform,
  OmitOp,
  PatchDropItem,
  DropMessage,
  IgnoreCredit,
  StaleCoalesce,
  StaleTexture,            // new at /2
  WrongHash,               // new at /2
  SpuriousTextureUpdate,   // new at /2
  DropResource,            // new at /2 (G2c2)
  Unpin,                   // new at /2 (G2c2)
  PerturbGlyph,            // new at /3 (G4e1/G4e2)
  PerturbVertex,           // new at /4 (G5w)
  PerturbShader,           // new at /5
  RetainSuperseded,        // ServedResources.retire() never retires
                           // a superseded hash, so the host's retained set grows unboundedly
  // New at /8. Declared on the
  // wire only in a /8 session; the adoption, decode and size-order sabotages act on them.
  AdoptSkipState,          // adoption declares structure without transforms or modulate
  AdoptNoRedraw,           // Q2: adoption does not queue the items' redraw
  AdoptSkipLayers,         // Q2: adoption leaves canvas layers unknown
  PerturbDecode,           // Q3: one texel flipped after a host decode, before hashing
  SizeBeforeAdopt,         // Q4: the presentation size is applied before the adoption walk
  AdoptRawShaderCode,      // Q5: an adopted shader publishes get_code() unpreprocessed
  AdoptSkipParams,         // Q5: adopted materials/shaders publish without their parameters
  // New at /11 (W11b). Declared
  // on the wire only in a /11 session.
  CvChurn,       // WB: content_version moves on every re-record, equal lists included (/10's rule)
  StaleDynamic,  // u8 stays null for one changed dynamic mesh from the sabotage frame on
  KeepCarried,   // the host keeps /10's lifelong carried set at /11 (W11a's codec flag, live too)
  // New at /11 (PM1).
  PerturbInstance,  // the encoder adds 1.0 to the first buffer float it writes, from the frame on
  StaleBuffer,      // the first multimesh whose buffer changes at or after the frame keeps its serial
  // New at /12 (PM5).
  PerturbSeed,   // the encoder adds 1 to the seed of the first particles entry it writes
  DropRestart,   // the first particles_restart at or after the frame is not counted
  // New at /12: they act on a particle-frozen seat only
  // (GRC_FREEZE_PARTICLES), which is why they need the grant, not just /12.
  FreezeDropEvents,    // from the frame on, the frozen seat's restart/emit events never reach the wire
  FreezeSendPositions, // from the frame on, the frozen seat's encoder emits per-frame positions
};
inline const char *to_wire(SabotageKind v) {
  switch (v) {
  case SabotageKind::None: return "";  // None is encoded as null
  case SabotageKind::FreezeFrame: return "freeze-frame";
  case SabotageKind::OmitUpdate: return "omit-update";
  case SabotageKind::PerturbTransform: return "perturb-transform";
  case SabotageKind::OmitOp: return "omit-op";
  case SabotageKind::PatchDropItem: return "patch-drop-item";
  case SabotageKind::DropMessage: return "drop-message";
  case SabotageKind::IgnoreCredit: return "ignore-credit";
  case SabotageKind::StaleCoalesce: return "stale-coalesce";
  case SabotageKind::StaleTexture: return "stale-texture";
  case SabotageKind::WrongHash: return "wrong-hash";
  case SabotageKind::SpuriousTextureUpdate: return "spurious-texture-update";
  case SabotageKind::DropResource: return "drop-resource";
  case SabotageKind::Unpin: return "unpin";
  case SabotageKind::PerturbGlyph: return "perturb-glyph";
  case SabotageKind::PerturbVertex: return "perturb-vertex";
  case SabotageKind::PerturbShader: return "perturb-shader";
  case SabotageKind::RetainSuperseded: return "retain-superseded";
  case SabotageKind::AdoptSkipState: return "adopt-skip-state";
  case SabotageKind::AdoptNoRedraw: return "adopt-no-redraw";
  case SabotageKind::AdoptSkipLayers: return "adopt-skip-layers";
  case SabotageKind::PerturbDecode: return "perturb-decode";
  case SabotageKind::SizeBeforeAdopt: return "size-before-adopt";
  case SabotageKind::AdoptRawShaderCode: return "adopt-raw-shader-code";
  case SabotageKind::AdoptSkipParams: return "adopt-skip-params";
  case SabotageKind::CvChurn: return "cv-churn";
  case SabotageKind::StaleDynamic: return "stale-dynamic";
  case SabotageKind::KeepCarried: return "keep-carried";
  case SabotageKind::PerturbInstance: return "perturb-instance";
  case SabotageKind::StaleBuffer: return "stale-buffer";
  case SabotageKind::PerturbSeed: return "perturb-seed";
  case SabotageKind::DropRestart: return "drop-restart";
  case SabotageKind::FreezeDropEvents: return "freeze-drop-events";
  case SabotageKind::FreezeSendPositions: return "freeze-send-positions";
  }
  return "";
}

struct EngineInfo {
  std::string version_string;
  std::string sha256;
  std::string display_server;
  std::string rendering_driver;
  std::string rendering_method;
};

struct CaptureInfo {
  std::uint32_t calibrator_version = 0;
  std::vector<std::string> hooks_planned;  // sorted ascending (byte order) by the encoder
  std::vector<std::string> hooks_omitted;  // sorted ascending (byte order) by the encoder
};

struct StreamInfo {
  std::string stream_id;
  bool has_connection = false;
  std::uint32_t connection = 0;
  Transport transport = Transport::File;
  Encoding encoding = Encoding::Full;
};

struct Stretch {
  StretchMode mode = StretchMode::Disabled;
  StretchAspect aspect = StretchAspect::Ignore;
  ScaleMode scale_mode = ScaleMode::Fractional;
};

// render-stream.md "Session record": the root's snap-to-pixel settings, new at
// /6, read through Viewport method binds at arm.
struct Snap2DInfo {
  bool transforms = false;
  bool vertices = false;
};

struct ViewportInfo {
  std::uint32_t canvas_cull_mask = 0xFFFFFFFFu;
  std::uint32_t root_canvas = kRootCanvasId;
  std::array<std::int32_t, 2> logical_size = {0, 0};
  Stretch stretch;
  RootSizePolicy root_size_policy = RootSizePolicy::Observe;
  // new at /6: the policy's declared presentation size. Equals
  // logical_size unless root_size_policy is Presentation.
  std::array<std::int32_t, 2> presentation_size = {0, 0};
  HostSizeStatus host_size_status = HostSizeStatus::Match;
  std::array<std::int32_t, 2> host_window_size = {0, 0};
  // new at /6: Viewport.get_oversampling() (float32), always positive.
  float font_oversampling = 1.0f;
  // new at /6 (D17): the root's snap_2d_transforms_to_pixel/_vertices_to_pixel project settings.
  Snap2DInfo snap_2d;
};

// render-stream.md "Canvas 2D": the session's `canvas2d` grant, version 1: how the host's renderer
// samples canvas textures whose filter uses mipmaps.
struct Canvas2dInfo {
  bool mipmap_blend_nearest = false;  // `mipmap_blend` "nearest", else "linear"
  std::uint32_t anisotropy = 4;       // 1, 2, 4, 8 or 16
  float mipmap_bias = 0.0f;           // finite
  int version = 1;
};

// render-stream.md "Canvas 2D": the root viewport state a `canvas2d` transaction carries, always
// complete. The clear colour is finite.
struct RootView {
  std::uint32_t canvas_cull_mask = 0xFFFFFFFFu;
  bool snap_2d_transforms = false;
  bool snap_2d_vertices = false;
  Color4 clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
};

// render-stream.md "Session record": a new session key, right after `features`.
struct PublicationInfo {
  PublicationMode mode = PublicationMode::EveryFrame;
  bool has_target_fps = false;  // false -> "target_fps": null
  std::int32_t target_fps = 0;
  // render-stream.md "Session record": the granted live credit window, 1 or 2.
  // Encoded only at /7; always 1 on a file stream. Defaults to 1 so every /6 caller that never
  // sets this field is unaffected.
  std::int32_t credit_window = 1;
};

// render-stream.md "Session record": resources.texture_delivery, {"mode":<D1 mode>,"encoder":null|<prefix>}.
struct TextureDeliveryDeclaration {
  std::string mode = "rgba";  // rgba|passthrough|basis-uastc|basis-etc1s|astc
  bool has_encoder = false;   // false -> "encoder": null
  std::string encoder;        // the params_id prefix, e.g. "basisu-1.60"
};

struct ResourcesInfo {
  Delivery delivery = Delivery::OutOfBand;
  std::uint64_t inline_max_bytes = 0;
  std::uint64_t max_payload_bytes = 1;
  std::vector<std::string> permitted_formats;  // sorted ascending (byte order) by the encoder
  Fetch fetch = Fetch::Directory;
  bool has_http_path = false;  // non-null exactly for fetch == Http
  std::string http_path;
  Auth auth = Auth::None;
  // render-stream.md "Session record": the host's declared texture-decode policy,
  // encoded as resources.decode.
  TextureDecode decode = TextureDecode::Off;
  // render-stream.md "Session record": the host's declared texture-delivery mode
  // and the encoder prefix, encoded as resources.texture_delivery.
  TextureDeliveryDeclaration texture_delivery;
  // Encoded as resources.mesh_dynamic (render-stream.md "Session record").
  MeshDynamicPolicy mesh_dynamic;
};

// render-stream.md "Session record": adoption is null (off) or {"mode":"arm","frame":<int >= 1>}, the
// arm-time late-join adoption declaration.
struct AdoptionInfo {
  bool present = false;  // false -> "adoption": null
  std::int32_t frame = 1;
};

// Session `features.unsupported_resources`: a resource kind this host
// refuses, and why -- canvas_texture on a headless host (canvas-texture-headless).
struct UnsupportedResource {
  std::string resource;
  std::string reason;
};

struct Features {
  std::vector<std::string> ops;
  std::vector<std::string> item_state;
  std::vector<std::string> resources;  // new at /2
  std::vector<UnsupportedResource> unsupported_resources;  // G2d; sorted by resource
  std::vector<std::string> observed_unsupported_ops;
  std::vector<std::string> unobserved;
  std::string publication = kPublication;
  // The supported canvas state keys, encoded after item_state (render-stream.md "Session record").
  std::vector<std::string> canvas_state;
};

struct Sabotage {
  SabotageKind kind = SabotageKind::None;  // None -> "sabotage": null
  std::uint64_t frame = 0;
  bool has_op = false;
  std::string op;
};

// render-stream.md "Session record": the session's declared shader-source policy,
// new at /5, following `resources`.
struct MaterialsInfo {
  ShaderPolicy shader_policy = ShaderPolicy::Source;
};

struct PreviewGrant {
  std::uint32_t page = 0, region = 0;
  std::string json;
};
using PreviewRegion = std::optional<std::array<std::uint32_t, 4>>;

struct Session {
  ProtocolVersion version = ProtocolVersion::V24;
  bool client_tweens = false;  // Live hello grant only; ordinary file sinks leave it off.
  bool input_echo = false;  // Live hello grant only.
  // Set by the host's switch, for live connections and file sinks alike.
  std::optional<Canvas2dInfo> canvas2d;
  int rigid3d = 0;  // The granted version, 0 when off. Live hello grant only.
  bool rigid3d_missing_solid = false;  // missing_resources of versions 3 and 4: solid, else omit.
  std::optional<PreviewGrant> loading_previews;  // /21 live hello grant only.
  bool client_flipbooks = false;  // Live hello grant only.
  std::string session_id;
  StreamInfo stream;
  EngineInfo engine;
  CaptureInfo capture;
  ViewportInfo viewport;
  ResourcesInfo resources;  // new at /2, between viewport and features
  MaterialsInfo materials;  // new at /5, between resources and features
  Features features;
  PublicationInfo publication;  // new at /6, between features and sabotage
  Sabotage sabotage;
  // Skip adds `"unknown_item_policy":"skip"` after `sabotage` (at
  // /4 and /5 only); Strict adds nothing, so a strict session is byte-identical to one encoded
  // before the policy existed.
  UnknownItemPolicy unknown_item_policy = UnknownItemPolicy::Strict;
  // The adoption declaration follows unknown_item_policy or sabotage (render-stream.md "Session record").
  AdoptionInfo adoption;
  // The non-root viewport mode follows adoption.
  ViewportsMode viewports = ViewportsMode::Off;
  Color4 clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
  Xform root_canvas_xform = kIdentityXform;
  Rect4 host_visible_rect = kZeroRect;
  Xform host_final_xform = kIdentityXform;
  float content_scale_factor = 1.0f;
};

// Snapshot and transaction records.

enum class TransactionStatus : std::uint8_t { Ok, CaptureFailure };
inline const char *to_wire(TransactionStatus v) {
  return v == TransactionStatus::Ok ? "ok" : "capture-failure";
}

enum class FailureReason : std::uint8_t {
  RootQueryFailed,
  PreExistingObject,
  MirrorCapacity,
  RootSizeEnforceFailed,
};
inline const char *to_wire(FailureReason v) {
  switch (v) {
  case FailureReason::RootQueryFailed: return "root-query-failed";
  case FailureReason::PreExistingObject: return "pre-existing-object";
  case FailureReason::MirrorCapacity: return "mirror-capacity";
  case FailureReason::RootSizeEnforceFailed: return "root-size-enforce-failed";
  }
  return "root-query-failed";
}

enum class UnsupportedReason : std::uint8_t {
  UnsupportedOp,
  UnsupportedState,
  NonRootViewport,
  ExtraCanvas,
  DrawIndexTie,
  DegenerateHostSize,
  UnknownTexture,       // new at /2: derived from an unsupported "unknown-texture" command
  UnsupportedTexture,   // new at /2: a texture-rect command naming an unsupported texture entry
  CanvasTextureHeadless,  // G2d: derived from an unsupported "canvas-texture-headless" command
  UnknownMesh,          // new at /4: derived from an unsupported "unknown-mesh" command
  SkinnedGeometry,      // new at /4: derived from an unsupported "skinned-geometry" command
  UnsupportedMesh,      // new at /4: an add_mesh command naming an unsupported mesh entry
  UnsupportedMaterial,  // new at /5: an item's effective material (or a texture it names) is unsupported
  UnknownMaterial,      // new at /5: canvas_item_set_material named a material RID the mirror never saw
  ParamType,            // new at /5: an instance shader parameter of an unsupported Variant type
  CanvasLight,          // new at /5: session-level, sticky -- canvas_light_attach_to_canvas observed
  // --- new at /6, all session-level ("item": null) -------------------------
  CanvasStackingTie,       // viewport_set_canvas_stacking: two attached canvases share (layer, sublayer)
  CanvasRepeat,             // canvas_set_item_mirroring/_repeat, while an item is refused its copies
  CanvasFollowViewport,     // canvas_set_parent, sticky
  GlobalCanvasTransform,    // viewport_set_global_canvas_transform differs from the arm-time stretch
  Snap2d,                   // viewport_set_snap_2d_transforms_to_pixel/_vertices_to_pixel
  // --- new at /11 (PM1) ---------------------------
  UnknownMultimesh,      // derived from an unsupported "unknown-multimesh" command
  UnsupportedMultimesh,  // an add_multimesh command naming an `unsupported` multimesh entry
  // --- new at /12 (PM5, render-stream.md "Particles") -----------------------------------
  UnknownParticles,      // derived from an unsupported "unknown-particles" command
  UnsupportedParticles,  // an add_particles command naming an `unsupported` particles entry
  // --- new at /16 (render-stream.md "Session record"), session-level ---------
  Viewport3d,      // viewport_attach_camera: a viewport renders 3D content
  ViewportHdr2d,   // viewport_set_use_hdr_2d
  ViewportMsaa2d,  // viewport_set_msaa_2d
  // canvas2d, session-level (render-stream.md "Canvas texture maps"): a live canvas texture has a
  // normal or specular map that cannot be delivered.
  CanvasTextureChannel,
  CanvasLightDirectional,
  CanvasLightShadow,
  CanvasLightTexture,
  CanvasLightOrder,
};
inline const char *to_wire(UnsupportedReason v) {
  switch (v) {
  case UnsupportedReason::UnsupportedOp: return "unsupported-op";
  case UnsupportedReason::UnsupportedState: return "unsupported-state";
  case UnsupportedReason::NonRootViewport: return "non-root-viewport";
  case UnsupportedReason::ExtraCanvas: return "extra-canvas";
  case UnsupportedReason::DrawIndexTie: return "draw-index-tie";
  case UnsupportedReason::DegenerateHostSize: return "degenerate-host-size";
  case UnsupportedReason::UnknownTexture: return "unknown-texture";
  case UnsupportedReason::UnsupportedTexture: return "unsupported-texture";
  case UnsupportedReason::CanvasTextureHeadless: return "canvas-texture-headless";
  case UnsupportedReason::UnknownMesh: return "unknown-mesh";
  case UnsupportedReason::SkinnedGeometry: return "skinned-geometry";
  case UnsupportedReason::UnsupportedMesh: return "unsupported-mesh";
  case UnsupportedReason::UnsupportedMaterial: return "unsupported-material";
  case UnsupportedReason::UnknownMaterial: return "unknown-material";
  case UnsupportedReason::ParamType: return "param-type";
  case UnsupportedReason::CanvasLight: return "canvas-light";
  case UnsupportedReason::CanvasStackingTie: return "canvas-stacking-tie";
  case UnsupportedReason::CanvasRepeat: return "canvas-repeat";
  case UnsupportedReason::CanvasFollowViewport: return "canvas-follow-viewport";
  case UnsupportedReason::GlobalCanvasTransform: return "global-canvas-transform";
  case UnsupportedReason::Snap2d: return "snap-2d";
  case UnsupportedReason::CanvasTextureChannel: return "canvas-texture-channel";
  case UnsupportedReason::CanvasLightDirectional: return "canvas-light-directional";
  case UnsupportedReason::CanvasLightShadow: return "canvas-light-shadow";
  case UnsupportedReason::CanvasLightTexture: return "canvas-light-texture";
  case UnsupportedReason::CanvasLightOrder: return "canvas-light-order";
  case UnsupportedReason::UnknownMultimesh: return "unknown-multimesh";
  case UnsupportedReason::UnsupportedMultimesh: return "unsupported-multimesh";
  case UnsupportedReason::UnknownParticles: return "unknown-particles";
  case UnsupportedReason::UnsupportedParticles: return "unsupported-particles";
  case UnsupportedReason::Viewport3d: return "viewport-3d";
  case UnsupportedReason::ViewportHdr2d: return "viewport-hdr-2d";
  case UnsupportedReason::ViewportMsaa2d: return "viewport-msaa-2d";
  }
  return "unsupported-op";
}

struct Failure {
  FailureReason reason = FailureReason::RootQueryFailed;
  std::string detail;
};

struct UnsupportedRef {
  std::string op;
  bool has_item = false;
  std::uint32_t item = 0;
  UnsupportedReason reason = UnsupportedReason::UnsupportedOp;
};

// The per-transaction account of what an
// `unknown_item_policy: "skip"` session left out. `present` is true exactly in such a session
// (the key is then in every transaction, zeros included) and false otherwise (no key at all).
// Complete, never patched, like `failures` and `unsupported`.
struct UnknownItems {
  bool present = false;
  std::uint64_t unknown_rids = 0;       // unknown canvas/item RIDs named since arming, not freed
  std::uint64_t withheld_items = 0;     // known items whose parent chain reaches one of them
  std::uint64_t withheld_commands = 0;  // the commands those withheld items hold now
  std::uint64_t unknown_calls = 0;      // hook calls that named an unknown RID, since arming
};

// The mirror's complete captured state for one frame.
struct SkeletonEntry {
  std::uint32_t id = 0;
  std::vector<float> floats;  // base followed by one transform per bone
};

struct PointLightEntry {
  std::uint32_t id = 0;
  std::uint32_t canvas = 0;
  std::uint32_t order = 0;
  std::int32_t blend = 0;
  std::uint32_t item_mask = 1;
  std::array<std::int32_t, 2> z = {-1024, 1024};
  std::array<std::int32_t, 2> layers = {0, 0};
  std::uint32_t texture = 0;
  // Transform, RGBA, energy, height, texture scale and texture offset.
  std::array<float, 15> floats = {1, 0, 0, 1, 0, 0, 1, 1, 1, 1, 1, 0, 1, 0, 0};
};

struct Snapshot {
  ProtocolVersion version = ProtocolVersion::V24;
  std::uint64_t seq = 0;
  std::uint64_t frame = 0;
  std::vector<Failure> failures;
  std::vector<UnsupportedRef> unsupported;
  UnknownItems unknown_items;
  // P3-TM (render-stream.md "Transaction record"): the host's shader time at this frame, set exactly
  // when the session carries it and the state holds an `ok` shader whose `uses` names `time`.
  std::optional<double> shader_time;
  std::optional<RootView> root_view;  // set exactly under the canvas2d grant
  // canvas2d: the global shader parameters whose value the host knows, strictly ascending by
  // param_name_less, a sampler's `tex` naming an entry of `textures`; null when there is none.
  // Shared and immutable: a patch from a base that holds the same table compares nothing.
  std::shared_ptr<const std::vector<Param>> globals;
  Filter default_texture_filter = Filter::Nearest;    // new at /2: never Default on the wire
  Repeat default_texture_repeat = Repeat::Disabled;   // new at /2: never Default on the wire
  // shared, immutable entries; a copy shares every chunk.
  SharedTable<CanvasState> canvases;  // sorted by id ascending
  SharedTable<ItemState> items;       // sorted by id ascending
  // the resource tables are shared tables too, so a snapshot
  // shares every resource entry that did not change since the previous one.
  SharedTable<TextureEntry> textures;    // sorted by id ascending; new at /2
  SharedTable<MeshEntry> meshes;         // sorted by id ascending; new at /4
  SharedTable<ShaderEntry> shaders;      // sorted by id ascending; new at /5
  SharedTable<MaterialEntry> materials;  // sorted by id ascending; new at /5
  // the host's non-root viewports, sorted by id ascending. Encoded at /16 only.
  std::vector<SkeletonEntry> skeletons;
  std::vector<PointLightEntry> lights;
  std::vector<ViewportEntry> viewports;
  // PM1: the multimeshes an add_multimesh command
  // of this state names, sorted by id ascending. Encoded at /11 only.
  std::vector<MultimeshEntry> multimeshes;
  // PM5: the emitters an add_particles of this state names, or
  // a published entry names as its subemitter, sorted by id ascending. Encoded at /12 only.
  std::vector<ParticlesEntry> particles;
  // PM5: the emit log's tail as of this frame (null: no emit yet). make_full() lists the chunk of
  // this frame, make_patch() the chunks in (base.frame, frame].
  std::shared_ptr<const EmitTail> emit_tail;

  TransactionStatus status() const {
    return failures.empty() ? TransactionStatus::Ok : TransactionStatus::CaptureFailure;
  }
};

// ----------------------------------------------------------------------------------- transaction (wire-level)

struct ItemEntry {
  ItemState state;
  bool commands_null = false;
};

// The wire-level transaction record: either a full copy of a Snapshot or a patch against a base
// Snapshot. `failures`/`unsupported`/`default_texture_filter`/`default_texture_repeat` are always
// complete, never patched (render-stream.md "Transaction record": "Both are present in full and
// in patch transactions").
struct Transaction {
  ProtocolVersion version = ProtocolVersion::V24;
  std::uint64_t seq = 0;
  std::uint64_t frame = 0;
  std::optional<std::uint64_t> t_us;  // Only on a granted /17 connection.
  Encoding encoding = Encoding::Full;
  std::optional<std::uint64_t> base_seq;
  std::vector<Failure> failures;
  std::vector<UnsupportedRef> unsupported;
  UnknownItems unknown_items;  // complete, never patched
  std::optional<double> shader_time;  // P3-TM: /10 on; complete, never patched
  std::optional<RootView> root_view;  // canvas2d only; complete, never patched
  // canvas2d, a state table keyed by name: every global in a full, the new and changed ones in a
  // patch, and the names that left it. Both in the order of Snapshot::globals.
  std::vector<Param> globals;
  std::vector<std::string> removed_globals;
  // true in a /11 patch whose `unsupported` equals
  // the base's, which then encodes as null. `unsupported` still holds the (equal) list.
  bool unsupported_as_base = false;
  Filter default_texture_filter = Filter::Nearest;
  Repeat default_texture_repeat = Repeat::Disabled;
  std::vector<std::uint32_t> removed_canvases;  // ascending
  std::vector<std::uint32_t> removed_items;     // ascending
  std::vector<std::uint32_t> removed_textures;  // ascending; new at /2
  std::vector<std::uint32_t> removed_meshes;    // ascending; new at /4
  std::vector<std::uint32_t> removed_shaders;    // ascending; new at /5
  std::vector<std::uint32_t> removed_materials;  // ascending; new at /5
  std::vector<CanvasState> canvases;             // ascending by id; full entries
  std::vector<ItemEntry> items;                  // ascending by id
  std::vector<TextureEntry> textures;            // ascending by id; new at /2; full entries
  std::vector<MeshEntry> meshes;                 // ascending by id; new at /4; full entries
  // render-stream.md "Meshes": the ids (ascending) of the dynamic entries in `meshes` whose
  // bodies the base already holds, so their `u8` is null ("the bytes you hold"). Set only by
  // make_patch() at /11; every other dynamic entry sends its bodies.
  std::vector<std::uint32_t> mesh_bodies_held;
  std::vector<ShaderEntry> shaders;      // ascending by id; new at /5; full entries
  std::vector<MaterialEntry> materials;  // ascending by id; new at /5; full entries
  // PM1: the multimesh entries (full
  // entries, ascending by id) and, on a patch, the base ids no longer in the table (ascending).
  // Each key is encoded only when non-empty, at /11 only.
  std::vector<MultimeshEntry> multimeshes;
  std::vector<std::uint32_t> removed_multimeshes;
  // The ids (ascending) of the `ok` entries in `multimeshes` whose floats the base already holds,
  // so their `buffer_f` is null (rule 3). Set only by make_patch() at /11; every other `ok` entry
  // writes its buffer.
  std::vector<std::uint32_t> multimesh_buffers_held;
  // Sabotage perturb-instance (rule 11): the encoder adds 1.0 to the first buffer float it writes.
  bool perturb_instance = false;
  // PM5: the particles entries (full entries, ascending by id), on a patch
  // the base ids no longer in the table (ascending), and the emits since the base, in call order.
  // Each key is encoded only when non-empty, at /12 only.
  std::vector<ParticlesEntry> particles;
  std::vector<std::uint32_t> removed_particles;
  std::vector<ParticleEmit> particle_emits;
  // render-stream.md "Non-root viewports": the viewport entries (full entries, ascending by
  // id) and, on a patch, the base ids no longer in the table (ascending). Each key is encoded only
  // when non-empty, at /16 only; their floats go in the trailing block viewport_f32.
  std::vector<SkeletonEntry> skeletons;
  std::vector<ViewportEntry> viewports;
  std::vector<std::uint32_t> removed_skeletons;
  std::vector<PointLightEntry> lights;
  std::vector<std::uint32_t> removed_lights;
  std::vector<std::uint32_t> removed_viewports;
  // Sabotage perturb-seed: the encoder adds 1 to the seed of the first particles entry it writes.
  bool perturb_seed = false;

  TransactionStatus status() const {
    return failures.empty() ? TransactionStatus::Ok : TransactionStatus::CaptureFailure;
  }
};

// ----------------------------------------------------------------------------------- resource record

// A standalone "resource" record (render-stream.md "Resource record"): `payload` is a complete
// render-stream-texture/1 byte sequence (built and hashed elsewhere -- rs_texture_payload, G2a).
// This codec only packages already-computed bytes; it performs no hashing of its own.
struct ResourceRecord {
  std::string hash;  // 64 lowercase hex, the sha256 of `payload`
  std::vector<std::uint8_t> payload;
};

// --- new at /15: resource hints (render-stream.md "Resource hint and unhint records") ------------------------

// The `cause` enum, in its spelling order.
enum class HintCause : std::uint8_t { Create, Warm, Predicted, Integrator };
inline const char *to_wire(HintCause c) {
  switch (c) {
    case HintCause::Create: return "create";
    case HintCause::Warm: return "warm";
    case HintCause::Predicted: return "predicted";
    case HintCause::Integrator: return "integrator";
  }
  return "create";
}

// A `resource_hint` record: the `ok` image entry's shape fields for `hash` (kind is always
// `texture`), its resource path while pristine, the cause and the priority.
struct ResourceHint {
  ProtocolVersion wire_version = ProtocolVersion::V24;
  std::string hash;  // 64 lowercase hex
  std::string format;
  bool has_source_format = false;  // false -> "source_format": null
  std::string source_format;
  std::int32_t width = 0;
  std::int32_t height = 0;
  bool mipmaps = false;
  std::uint64_t payload_bytes = 0;
  std::vector<TextureVariant> variants;
  bool has_path = false;  // false -> "path": null
  std::string path;
  HintCause cause = HintCause::Create;
  std::uint64_t priority = 0;
};

// render-stream.md "Input echo": one viewer's echo record for the transaction `seq_txn` at
// `frame`. `ids` are distinct positive tag sequences; `verified_ids` is a subset of them.
struct InputEchoRecord {
  std::uint64_t seq_txn = 0;
  std::uint64_t frame = 0;
  std::uint64_t run = 0;
  std::vector<std::uint64_t> ids;
  std::vector<std::uint64_t> verified_ids;
};

// ----------------------------------------------------------------------------------- end

// End record.

enum class EndReason : std::uint8_t { Shutdown, Disarm };
inline const char *to_wire(EndReason v) { return v == EndReason::Shutdown ? "shutdown" : "disarm"; }

struct EndStats {
  std::uint64_t bytes_total = 0;
  std::uint64_t encode_ns_total = 0;
  std::uint64_t snapshot_ns_total = 0;
  std::uint64_t diff_ns_total = 0;
  std::uint64_t max_record_bytes = 0;
  std::uint64_t full_transactions = 0;
  std::uint64_t patch_transactions = 0;
  std::uint64_t resource_records = 0;  // new at /2
  std::uint64_t resource_bytes = 0;    // new at /2
};

struct End {
  std::uint64_t transactions = 0;
  EndReason reason = EndReason::Shutdown;
  EndStats stats;
};

}  // namespace rs2
}  // namespace grc

#endif  // GRC_RS2_SNAPSHOT_H
