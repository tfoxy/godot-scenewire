#pragma once

#include "rs_dev_paths.h"
#include "rs_opacity.h"
#include "rs_hook_admission.h"
#include "rs_platform.h"
#include "hooks.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>

#include "abi.h"
#include "iface.h"
#include "report.h"
#include "rs_canvas_texture_shim.h"
#include "rs_mesh_payload.h"
#include "rs_mirror.h"
#include "rs_standby.h"
#include "rs_particles_shim.h"
#include "rs_registry.h"
#include "rs_rid_map.h"
#include "rs_resource_log.h"
#include "rs_sha256.h"
#include "rs_shader_clock.h"
#include "rs_shader_payload.h"
#include "rs_texture_decode.h"
#include "rs_texture_cache.h"
#include "rs_texture_delivery.h"
#include "rs_texture_payload.h"
#include "rs_texture_release.h"
#include "rs_evict.h"
#include "rs_payload_rest.h"
#include "rs_texture_source.h"
#include "rs_texture_worker.h"
#include "rs_variant.h"

// Recording shared by two forms of one hook. Inlined into each, so the second form adds no call.
#if defined(__GNUC__)
#define GRC_HOOK_INLINE inline __attribute__((always_inline))
#else
#define GRC_HOOK_INLINE inline
#endif

#pragma GCC visibility push(hidden)

namespace grc {
namespace hooks_impl {
//   159: virtual void texture_set_size_override(RID p_texture, int p_width, int p_height) = 0;
using FnTextureSetSizeOverride = void (*)(void *, RID, int, int);
//   1770: virtual void free(RID) = 0;
using FnFree = void (*)(void *, RID);
//
// Multimesh API (rendering_server.h:466-517).
//
//   468: virtual RID multimesh_create() = 0;                                   (FnCreate)
//   484: virtual void multimesh_allocate_data(RID p_multimesh, int p_instances,
//            MultimeshTransformFormat p_transform_format, bool p_use_colors = false,
//            bool p_use_custom_data = false, bool p_use_indirect = false) = 0;
using FnMultimeshAllocateData = void (*)(void *, RID, int, int32_t, bool, bool, bool);
//   511: virtual void multimesh_set_physics_interpolated(RID p_multimesh,
//            bool p_interpolated) = 0;                                           (FnRidBool)
//   515: virtual void multimesh_set_visible_instances(RID p_multimesh, int p_visible) = 0;
//        (FnRidInt)
//
// Particles API (rendering_server.h:770-842).
//
//   particles_create (FnCreate); set_mode/set_transform_align/set_draw_order (FnRidEnum);
//   set_emitting/set_one_shot/set_use_local_coordinates/set_interpolate/set_fractional_delta
//   (FnRidBool); set_amount/set_fixed_fps/set_draw_passes (FnRidInt); set_seed (FnRidU32);
//   set_process_material/set_subemitter (FnSetMaterial); request_process/restart (FnRidOnly);
//   set_custom_aabb (FnMeshSetCustomAabb); and:
using FnRidFloat = void (*)(void *, RID, float);     // amount_ratio, request_process_time, ...
using FnRidDouble = void (*)(void *, RID, double);   // lifetime, pre_process_time, speed_scale
// 4.7.2 particles_request_process_time: time and residual (rendering_server.h:445).
using FnRidFloatFloat = void (*)(void *, RID, float, float);
using FnParticlesSetTrails = void (*)(void *, RID, bool, float);
using FnParticlesSetTrailBindPoses = void (*)(void *, RID, const Vector<Transform3D> *);
using FnParticlesSetDrawPassMesh = void (*)(void *, RID, int, RID);
using FnParticlesSetTransform3d = void (*)(void *, RID, const Transform3D *);
using FnParticlesSetVector3 = void (*)(void *, RID, const Vector3 *);
//   1565: virtual void canvas_item_set_modulate(RID, const Color &) = 0;
//   1566: virtual void canvas_item_set_self_modulate(RID, const Color &) = 0;
using FnSetModulate = void (*)(void *, RID, const Color *);
//   1550: virtual RID canvas_item_create() = 0;
//    397: virtual RID mesh_create() = 0;
//   1525: virtual RID canvas_create() = 0;
using FnCreate = RID (*)(void *);
//   1605: virtual void canvas_item_clear(RID) = 0;
//    450: virtual void mesh_clear(RID) = 0;
using FnRidOnly = void (*)(void *, RID);
//   1608: virtual void canvas_item_set_material(RID, RID) = 0;
//   1031: virtual void viewport_attach_canvas(RID p_viewport, RID p_canvas) = 0;
//   1551: virtual void canvas_item_set_parent(RID p_item, RID p_parent) = 0;
using FnSetMaterial = void (*)(void *, RID, RID);
//    441: virtual void mesh_set_custom_aabb(RID, const AABB &) = 0;
using FnMeshSetCustomAabb = void (*)(void *, RID, const AABB *);
//   1556: virtual void canvas_item_set_visible(RID p_item, bool p_visible) = 0;
//   1562: virtual void canvas_item_set_clip(RID p_item, bool p_clip) = 0;
//   1569: virtual void canvas_item_set_draw_behind_parent(RID p_item, bool p_enable) = 0;
//   1600: virtual void canvas_item_set_z_as_relative_to_parent(RID p_item, bool p_enable) = 0;
using FnRidBool = void (*)(void *, RID, bool);
//   1567: virtual void canvas_item_set_visibility_layer(RID p_item,
//                                                       uint32_t p_visibility_layer) = 0;
using FnRidU32 = void (*)(void *, RID, uint32_t);
//   1599: virtual void canvas_item_set_z_index(RID p_item, int p_z) = 0;
//   1606: virtual void canvas_item_set_draw_index(RID p_item, int p_index) = 0;
using FnRidInt = void (*)(void *, RID, int);
//
// --- calibrator 4 (optional): the draw-order fields the
// mirror held at RenderingServer defaults until now ---------------------------
//
// --- calibrator 5 (optional): , textures --------------------
//
//    150: virtual RID texture_2d_placeholder_create() = 0;
//   1534: virtual RID canvas_texture_create() = 0;
//         (FnCreate)
//    158: virtual void texture_replace(RID p_texture, RID p_by_texture) = 0;
//         (FnSetMaterial: two RIDs)
//   1040: virtual void viewport_set_default_canvas_item_texture_filter(RID p_viewport,
//                                                      CanvasItemTextureFilter p_filter) = 0;
//   1041: virtual void viewport_set_default_canvas_item_texture_repeat(RID p_viewport,
//                                                      CanvasItemTextureRepeat p_repeat) = 0;
//   1545: virtual void canvas_texture_set_texture_filter(RID p_canvas_texture,
//                                                        CanvasItemTextureFilter p_filter) = 0;
//   1546: virtual void canvas_texture_set_texture_repeat(RID p_canvas_texture,
//                                                        CanvasItemTextureRepeat p_repeat) = 0;
//   1553: virtual void canvas_item_set_default_texture_filter(RID p_item,
//                                                             CanvasItemTextureFilter p_filter) = 0;
//   1554: virtual void canvas_item_set_default_texture_repeat(RID p_item,
//                                                             CanvasItemTextureRepeat p_repeat) = 0;
using FnRidEnum = void (*)(void *, RID, int32_t);
using FnCanvasTextureSetChannel = void (*)(void *, RID, int32_t, RID);
//   1603: virtual void canvas_item_attach_skeleton(RID, RID) = 0;
//         (FnSetMaterial: the same ABI as canvas_item_set_material)
//
// --- calibrator 8 (optional): -- materials and canvas shaders: three
// silent holes closed (every material's shader, every CanvasItemMaterial shader, inherited
// materials), a canvas field and two typed refusals -----------------------------------------
//
//    230: virtual RID shader_create() = 0;
//    262: virtual RID material_create() = 0;
//         (FnCreate: the same ABI as mesh_create / canvas_item_create / canvas_create)
//    239: virtual void shader_set_default_texture_parameter(RID, const StringName &, RID,
//                                                           int = 0) = 0;
using FnShaderSetDefaultTextureParameter = void (*)(void *, RID, const void *, RID, int32_t);
//    263: virtual RID material_create_from_shader(RID, int, RID) = 0;
using FnMaterialCreateFromShader = RID (*)(void *, RID, int32_t, RID);
//
// The viewport hooks are planned as a family when calibration provides every slot and
// GRC_VIEWPORTS is enabled.
//
//    140: virtual RID texture_proxy_create(RID p_base) = 0;
//   1016: virtual RID viewport_get_texture(RID p_viewport) const = 0;
using FnRidToRid = RID (*)(void *, RID);

//    983: virtual void viewport_set_active(RID p_viewport, bool p_active) = 0;
//   1026: virtual void viewport_set_disable_3d(RID p_viewport, bool p_disable) = 0;
//   1027: virtual void viewport_set_disable_2d(RID p_viewport, bool p_disable) = 0;
//   1034: virtual void viewport_set_transparent_background(RID p_viewport, bool p_enabled) = 0;
//   1035: virtual void viewport_set_use_hdr_2d(RID p_viewport, bool p_use_hdr) = 0;
//   1037: virtual void viewport_set_snap_2d_transforms_to_pixel(RID p_viewport, bool p_enabled) = 0;
//   1038: virtual void viewport_set_snap_2d_vertices_to_pixel(RID p_viewport, bool p_enabled) = 0;
//         (FnRidBool)
//    985: virtual void viewport_set_canvas_cull_mask(RID p_viewport, uint32_t p_canvas_cull_mask) = 0;
//         (FnRidU32)
//   1004: virtual void viewport_set_update_mode(RID p_viewport, ViewportUpdateMode p_mode) = 0;
//   1013: virtual void viewport_set_clear_mode(RID p_viewport, ViewportClearMode p_clear_mode) = 0;
//   1075: virtual void viewport_set_msaa_2d(RID p_viewport, ViewportMSAA p_msaa) = 0;
//         (FnRidEnum)

// canvas2d: the global shader parameter calls, planned only with GRC_CANVAS2D.
//   virtual void global_shader_parameter_add(const StringName &p_name,
//                  GlobalShaderParameterType p_type, const Variant &p_value) = 0;
using FnGlobalShaderAdd = void (*)(void *, const void *, int32_t, const void *);
//   virtual void global_shader_parameter_remove(const StringName &p_name) = 0;
using FnGlobalShaderRemove = void (*)(void *, const void *);
//   virtual void global_shader_parameter_set(const StringName &p_name, const Variant &p_value) = 0;
//   virtual void global_shader_parameter_set_override(const StringName &p_name,
//                                                     const Variant &p_value) = 0;
using FnGlobalShaderSet = void (*)(void *, const void *, const void *);

// Hook ids. The first eight are the gate -1 set and are required; the rest are
// optional (see hooks.h).
enum HookId : size_t {
  kAddRect,
  kAddTextureRect,
  kAddTextureRectRegion,
  kAddMsdfTextureRectRegion,
  kAddPolygon,
  kTexture2dCreate,
  kTexture2dUpdate,
  kFree,
  kRequiredHookCount,
  kAddTriangleArray = kRequiredHookCount,
  kAddMesh,
  kAddMultimesh,
  kAddNinePatch,
  kAddPrimitive,
  kAddLine,
  kAddPolyline,
  kAddCircle,
  kAddSetTransform,
  kSetTransform,
  kSetModulate,
  kCanvasItemCreate,
  kCanvasItemClear,
  kSetMaterial,
  kMeshCreate,
  kMeshAddSurface,
  kMeshUpdateVertexRegion,
  kMeshUpdateAttributeRegion,
  kMeshClear,
  kMeshSetCustomAabb,
  kShaderCreateFromCode,
  kShaderSetCode,
  kMaterialSetParam,
  // calibrator 3
  kViewportAttachCanvas,
  kViewportSetCanvasTransform,
  kCanvasCreate,
  kSetParent,
  kSetVisible,
  kSetClip,
  kSetCustomRect,
  kSetSelfModulate,
  kSetVisibilityLayer,
  kSetZIndex,
  kSetDrawIndex,
  // calibrator 4
  kSetZAsRelative,
  kSetDrawBehindParent,
  // calibrator 5
  kTexture2dPlaceholderCreate,
  kTextureReplace,
  kViewportSetDefaultTextureFilter,
  kViewportSetDefaultTextureRepeat,
  kCanvasTextureCreate,
  kCanvasTextureSetChannel,
  kCanvasTextureSetShadingParameters,
  kCanvasTextureSetTextureFilter,
  kCanvasTextureSetTextureRepeat,
  kSetDefaultTextureFilter,
  kSetDefaultTextureRepeat,
  kAddLcdTextureRectRegion,
  // calibrator 6
  kAddClipIgnore,
  // calibrator 7
  kMeshCreateFromSurfaces,
  kMeshUpdateSkinRegion,
  kMeshUpdateIndexRegion,
  kMeshSurfaceRemove,
  kAddMultiline,
  kAddParticles,
  kAddAnimationSlice,
  kAttachSkeleton,
  // calibrator 8
  kShaderCreate,
  kShaderSetDefaultTextureParameter,
  kMaterialCreate,
  kMaterialCreateFromShader,
  kMaterialSetShader,
  kMaterialSetNextPass,
  kMaterialSetRenderPriority,
  kSetCanvasModulate,
  kSetUseParentMaterial,
  kSetInstanceShaderParameter,
  kCanvasLightAttachToCanvas,
  // calibrator 9
  kViewportRemoveCanvas,
  kViewportSetGlobalCanvasTransform,
  kViewportSetCanvasStacking,
  kCanvasSetItemMirroring,
  kCanvasSetItemRepeat,
  kCanvasSetParent,
  // calibrator 10 (G8kc): conditional, see hooks_plan
  kTextureSetPath,
  // CG1 (calibrator 9 record slots 484/495): conditional, see
  // hooks_plan
  kSetCopyToBackbuffer,
  kSetCanvasGroupMode,
  // P3-CK (render-stream.md "Transaction record", record slot 552): conditional, see hooks_plan
  kDraw,
  // PM1 (calibrator record slots 102-126): conditional, see
  // hooks_plan
  kMultimeshCreate,
  kMultimeshAllocateData,
  kMultimeshSetMesh,
  kMultimeshInstanceSetTransform,
  kMultimeshInstanceSetTransform2d,
  kMultimeshInstanceSetColor,
  kMultimeshInstanceSetCustomData,
  kMultimeshSetCustomAabb,
  kMultimeshSetBuffer,
  kMultimeshSetBufferInterpolated,
  kMultimeshSetPhysicsInterpolated,
  kMultimeshSetVisibleInstances,
  // PM5 (calibrator record slots 223-258): conditional, see
  // hooks_plan
  kParticlesCreate,
  kParticlesSetMode,
  kParticlesSetEmitting,
  kParticlesSetAmount,
  kParticlesSetAmountRatio,
  kParticlesSetLifetime,
  kParticlesSetOneShot,
  kParticlesSetPreProcessTime,
  kParticlesRequestProcessTime,
  kParticlesSetExplosivenessRatio,
  kParticlesSetRandomnessRatio,
  kParticlesSetCustomAabb,
  kParticlesSetSpeedScale,
  kParticlesSetUseLocalCoordinates,
  kParticlesSetProcessMaterial,
  kParticlesSetFixedFps,
  kParticlesSetInterpolate,
  kParticlesSetFractionalDelta,
  kParticlesSetCollisionBaseSize,
  kParticlesSetSeed,
  kParticlesSetTransformAlign,
  kParticlesSetTrails,
  kParticlesSetTrailBindPoses,
  kParticlesRequestProcess,
  kParticlesRestart,
  kParticlesSetSubemitter,
  kParticlesEmit,
  kParticlesSetDrawOrder,
  kParticlesSetDrawPasses,
  kParticlesSetDrawPassMesh,
  kParticlesSetEmissionTransform,
  kParticlesSetEmitterVelocity,
  kParticlesSetInterpToEnd,
  // UIT (record slot 461): conditional like PM1's, /11 only
  kSetUseIdentityTransform,
  // Records the logical size override declared in render-stream.md "Textures and variants".
  kTextureSetSizeOverride,
  // VS2 (viewport-surfaces-design.md Q3a, family `viewport`): conditional on GRC_VIEWPORTS only,
  // see hooks_plan. Contiguous, kFirstViewportHook..kLastViewportHook.
  kTextureProxyCreate,
  kTextureProxyUpdate,
  kViewportCreate,
  kViewportSetSize,
  kViewportSetActive,
  kViewportSetParentViewport,
  kViewportSetCanvasCullMask,
  kViewportSetUpdateMode,
  kViewportSetClearMode,
  kViewportGetTexture,
  kViewportSetDisable3d,
  kViewportSetDisable2d,
  kViewportAttachCamera,
  kViewportSetScenario,
  kViewportSetTransparentBackground,
  kViewportSetUseHdr2d,
  kViewportSetSnap2dTransformsToPixel,
  kViewportSetSnap2dVerticesToPixel,
  kViewportSetMsaa2d,
  kInstanceSetScenario,
  // canvas2d: conditional, see hooks_plan
  kGlobalShaderParameterAdd,
  kGlobalShaderParameterRemove,
  kGlobalShaderParameterSet,
  kGlobalShaderParameterSetOverride,
  // Only on an engine without a frame callback, see hooks_plan
  kSync,
  kSkeletonCreate,
  kSkeletonAllocate,
  kSkeletonBone,
  kSkeletonBase,
  kSkeletonBatch,
  kLightCreate,
  kLightMode,
  kLightEnabled,
  kLightScale,
  kLightTransform,
  kLightTexture,
  kLightOffset,
  kLightColor,
  kLightHeight,
  kLightEnergy,
  kLightZRange,
  kLightLayerRange,
  kLightItemMask,
  kLightBlend,
  kLightShadow,
  kItemLightMask,
  kHookCount,
};

constexpr HookId kFirstMultimeshHook = kMultimeshCreate;
constexpr HookId kLastMultimeshHook = kMultimeshSetVisibleInstances;
constexpr HookId kFirstParticlesHook = kParticlesCreate;
constexpr HookId kLastParticlesHook = kParticlesSetInterpToEnd;
constexpr HookId kFirstGlobalShaderHook = kGlobalShaderParameterAdd;
constexpr HookId kLastGlobalShaderHook = kGlobalShaderParameterSetOverride;
constexpr HookId kFirstViewportHook = kTextureProxyCreate;
constexpr HookId kLastViewportHook = kInstanceSetScenario;
constexpr size_t kViewportHookCount = 20;
static_assert(kLastViewportHook - kFirstViewportHook + 1 == kViewportHookCount,
              "family `viewport` is twenty contiguous hooks");

extern void *g_original[kHookCount];
extern HookAdmission g_attachment_admission;
extern HookAdmission g_lean_admission;
extern std::atomic<uint64_t> g_hook_entries;
extern std::atomic<uint64_t> g_count[kHookCount];
extern bool g_omitted[kHookCount];
extern bool g_skipped[kHookCount];
extern bool g_size_override_hooked;
void adopt_size_override(uint64_t rid);
extern bool g_multimesh_hooked;
#if SCENEWIRE_DEV_PATHS
extern std::atomic<uint64_t> g_mm_seen[kHookCount];
extern std::atomic<uint64_t> g_mm_accepted[kHookCount];
extern std::atomic<uint64_t> g_mm_changed[kHookCount];
#endif
extern bool g_particles_hooked;
#if SCENEWIRE_DEV_PATHS
extern std::atomic<uint64_t> g_pt_seen[kHookCount];
extern std::atomic<uint64_t> g_pt_accepted[kHookCount];
extern std::atomic<uint64_t> g_pt_changed[kHookCount];
#endif
extern std::vector<std::string> g_planned_names;
extern std::vector<std::string> g_omitted_names;
extern std::atomic<bool> g_viewports_live;
extern bool g_viewport_no_adjacency;
extern int g_canvas2d;  // GRC_CANVAS2D, set before hooks_plan()
extern std::atomic<uint64_t> g_frame;
extern std::atomic<uint64_t> g_log_frame;

template <typename Fn>
inline Fn original(HookId id) {
  return reinterpret_cast<Fn>(g_original[id]);
}

extern constinit thread_local uint64_t t_hook_seq GRC_INITIAL_EXEC_TLS;

inline void bump(HookId id) {
  g_count[id].fetch_add(1, std::memory_order_relaxed);
  ++t_hook_seq;
}

// the registry's create tap, beside bump() in every tracked
// create hook and at the same guard level (t_internal creates are neither counted nor recorded).
// GRC_ADOPT=off: one relaxed load and a predictable branch.
inline void registry_create(uint64_t rid, rs::RegistryKind kind) {
  if (rs::registry_on()) {
    rs::registry_note_create(rid, kind);
  }
}

// LAR3 (rs_registry.h RegistryValue): the engine values the shader and material taps record, held
// by reference. A String copy is a reference-count increment (constructor 1, "from String"); a
// Variant copy is variant_new_copy (a reference-count increment for an array or a String). One
// allocation each: the holder is the shared_ptr's own block (aliasing constructor).
struct HeldString {
  alignas(8) unsigned char data[8] = {};
  bool made = false;
  HeldString() = default;
  HeldString(const HeldString &) = delete;
  HeldString &operator=(const HeldString &) = delete;
  ~HeldString() {
    if (made) {
      const GDExtensionPtrDestructor dtor =
          g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING);
      if (dtor != nullptr) dtor(data);
    }
  }
};

inline rs::RegistryValue registry_held_string(const void *string) {
  if (string == nullptr || g_iface.variant_get_ptr_constructor == nullptr) {
    return nullptr;
  }
  const GDExtensionPtrConstructor copy =
      g_iface.variant_get_ptr_constructor(GDEXTENSION_VARIANT_TYPE_STRING, 1);
  if (copy == nullptr) {
    return nullptr;
  }
  auto held = std::make_shared<HeldString>();
  const GDExtensionConstTypePtr args[1] = {string};
  copy(held->data, args);
  held->made = true;
  return rs::RegistryValue(held, held->data);
}

inline uint64_t current_frame() { return g_frame.load(std::memory_order_relaxed); }

extern std::atomic<bool> g_shader_time_carried;

// Distinct entries kept per optional hook, and elements kept per captured array.
constexpr size_t kMaxEntries = 32;
constexpr size_t kMaxElements = 64;
constexpr size_t kMaxRegionBytes = 64;

struct RectCapture {
  uint64_t item;
  Rect2 rect;
  Color color;
  bool antialiased;
};

struct PolygonCapture {
  uint64_t item;
  std::vector<Point2> points;
  int64_t points_total;
  std::vector<Color> colors;
  int64_t colors_total;
  int64_t uvs_count;
  uint64_t texture;
};

struct ImageCapture {
  uint64_t rid;
  uint64_t frame;
  int64_t layer;
  bool details;
  int64_t width;
  int64_t height;
  int64_t format;
  int64_t data_size;
};

// Shared bookkeeping of every deduplicated capture: how often an identical call
// arrived, and in which frames.
struct Seen {
  uint64_t calls = 0;
  uint64_t first_frame = 0;
  uint64_t last_frame = 0;
};

// A plain-data key compared bytewise. Keys are zero-filled before their fields
// are set, so padding never makes two identical calls look different.
template <typename Key>
struct PodEntry {
  static_assert(std::is_trivially_copyable_v<Key>, "PodEntry keys are compared with memcmp");
  Key key;
  Seen seen;
  bool same_as(const PodEntry &other) const {
    return std::memcmp(&key, &other.key, sizeof(Key)) == 0;
  }
  // HC6: a hash of the key's bytes (padding is zero-filled), for Log's index.
  std::uint64_t hash() const {
    unsigned char bytes[sizeof(Key)];
    std::memcpy(bytes, &key, sizeof(Key));
    std::uint64_t h = 0x9E3779B97F4A7C15ull ^ sizeof(Key);
    std::size_t i = 0;
    for (; i + 8 <= sizeof(Key); i += 8) {
      std::uint64_t word;
      std::memcpy(&word, bytes + i, 8);
      h = (h ^ word) * 0xBF58476D1CE4E5B9ull;
      h ^= h >> 31;
    }
    for (; i < sizeof(Key); ++i) {
      h = (h ^ bytes[i]) * 0x94D049BB133111EBull;
    }
    return h ^ (h >> 29);
  }
};

// Zero-fills a key in place (padding included) before its fields are set.
template <typename Key>
inline void zero(Key *key) {
  static_assert(std::is_trivially_copyable_v<Key>, "keys are compared with memcmp");
  std::memset(static_cast<void *>(key), 0, sizeof(Key));
}

template <typename Entry>
struct Log {
  std::vector<Entry> entries;
  uint64_t dropped = 0;
  size_t cap = kMaxEntries;  // distinct entries kept
  // HC6: for a hashable entry (PodEntry), an open-addressed index of `entries` (slot = position
  // + 1, 0 = empty; at least twice `cap` slots, never erased: entries only grow), so a call finds
  // its identical entry, or learns there is none, without comparing it to every kept entry. The
  // entries, their order and their counts are what the linear scan gives.
  std::vector<uint32_t> index;
};

// The two texture-rect draws (full capture since calibrator 5) keep more
// distinct entries: a scene redraws them per glyph and per sprite.
constexpr size_t kMaxTextureRectEntries = 256;

extern std::mutex g_mutex;
#if SCENEWIRE_DEV_PATHS
extern bool g_validation_logs;
#else
constexpr bool g_validation_logs = false;
#endif

// Records `entry` (under g_mutex): bumps an identical entry, or appends a new
// one while there is room, or counts it as dropped.
template <typename Entry>
static void log_entry_impl(Log<Entry> *log, Entry entry) {
  const uint64_t frame = current_frame();
  if constexpr (requires { entry.hash(); }) {
    const uint64_t h = entry.hash();
    std::lock_guard<std::mutex> lock(g_mutex);
    if (log->index.empty()) {
      size_t slots = 16;
      while (slots < log->cap * 2) {
        slots *= 2;
      }
      log->index.assign(slots, 0);
    }
    const size_t mask = log->index.size() - 1;
    size_t i = static_cast<size_t>(h) & mask;
    for (; log->index[i] != 0; i = (i + 1) & mask) {
      Entry &existing = log->entries[log->index[i] - 1];
      if (existing.same_as(entry)) {
        ++existing.seen.calls;
        existing.seen.last_frame = frame;
        return;
      }
    }
    if (log->entries.size() >= log->cap) {
      ++log->dropped;
      return;
    }
    entry.seen.calls = 1;
    entry.seen.first_frame = frame;
    entry.seen.last_frame = frame;
    log->entries.push_back(std::move(entry));
    log->index[i] = static_cast<uint32_t>(log->entries.size());
    return;
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  for (Entry &existing : log->entries) {
    if (existing.same_as(entry)) {
      ++existing.seen.calls;
      existing.seen.last_frame = frame;
      return;
    }
  }
  if (log->entries.size() >= log->cap) {
    ++log->dropped;
    return;
  }
  entry.seen.calls = 1;
  entry.seen.first_frame = frame;
  entry.seen.last_frame = frame;
  log->entries.push_back(std::move(entry));
}
// The macro keeps a call's arguments (the entry it builds) from being evaluated when the logs are off.
#define log_entry(...)             \
  do {                             \
    if (g_validation_logs) {       \
      log_entry_impl(__VA_ARGS__); \
    }                              \
  } while (0)

template <typename T>
inline bool same_bits(const std::vector<T> &a, const std::vector<T> &b) {
  return a.size() == b.size() &&
         (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0);
}

// Array-carrying draws: triangle arrays, primitives and polylines.
struct GeometryEntry {
  uint64_t item = 0;
  std::vector<int32_t> indices;
  int64_t indices_total = 0;
  std::vector<Point2> points;
  int64_t points_total = 0;
  std::vector<Color> colors;
  int64_t colors_total = 0;
  std::vector<Point2> uvs;
  int64_t uvs_total = 0;
  int64_t bones_total = 0;
  int64_t weights_total = 0;
  uint64_t texture = 0;
  int64_t count = 0;
  float width = 0.0f;
  bool antialiased = false;
  Seen seen;

  bool same_as(const GeometryEntry &o) const {
    return item == o.item && indices_total == o.indices_total && points_total == o.points_total &&
           colors_total == o.colors_total && uvs_total == o.uvs_total &&
           bones_total == o.bones_total && weights_total == o.weights_total &&
           texture == o.texture && count == o.count &&
           std::memcmp(&width, &o.width, sizeof(float)) == 0 && antialiased == o.antialiased &&
           same_bits(indices, o.indices) && same_bits(points, o.points) &&
           same_bits(colors, o.colors) && same_bits(uvs, o.uvs);
  }
};

struct NinePatchKey {
  uint64_t item;
  Rect2 rect;
  Rect2 source;
  uint64_t texture;
  Vector2 topleft;
  Vector2 bottomright;
  int32_t x_axis_mode;
  int32_t y_axis_mode;
  Color modulate;
  bool draw_center;
};

struct LineKey {
  uint64_t item;
  Point2 from;
  Point2 to;
  Color color;
  float width;
  bool antialiased;
};

struct CircleKey {
  uint64_t item;
  Point2 position;
  float radius;
  Color color;
  bool antialiased;
};

struct ItemTransformKey {
  uint64_t item;
  Transform2D transform;
};

struct ItemColorKey {
  uint64_t item;
  Color color;
};

struct AddMeshKey {
  uint64_t item;
  uint64_t mesh;
  Transform2D transform;
  Color modulate;
  uint64_t texture;
};

struct RidTripleKey {
  uint64_t a;
  uint64_t b;
  uint64_t c;
};

struct MeshSurfaceKey {
  uint64_t mesh;
  int32_t primitive;
  uint64_t format;
  int64_t vertex_data_size;
  int64_t attribute_data_size;
  int64_t skin_data_size;
  uint32_t vertex_count;
  int64_t index_data_size;
  uint32_t index_count;
  AABB aabb;
};

struct RegionKey {
  uint64_t mesh;
  int32_t surface;
  int32_t offset;
  int64_t data_size;
  uint32_t head_size;
  uint8_t head[kMaxRegionBytes];
};

struct MeshAabbKey {
  uint64_t mesh;
  AABB aabb;
};

// An item and one scalar state value (bool, int or uint32 widened to int64).
struct ItemValueKey {
  uint64_t item;
  int64_t value;
};

struct ItemCustomRectKey {
  uint64_t item;
  bool enabled;
  Rect2 rect;
};

struct ViewportCanvasTransformKey {
  uint64_t viewport;
  uint64_t canvas;
  Transform2D transform;
};

// Calibrator 9: CanvasLayer stacking/attachment and canvas-item
// mirroring/repeat.
struct ViewportTransformKey {
  uint64_t viewport;
  Transform2D transform;
};

struct CanvasStackingKey {
  uint64_t viewport;
  uint64_t canvas;
  int32_t layer;
  int32_t sublayer;
};

struct CanvasItemMirroringKey {
  uint64_t canvas;
  uint64_t item;
  Point2 mirroring;
};

struct CanvasItemRepeatKey {
  uint64_t item;
  Point2 repeat_size;
  int32_t repeat_times;
};

struct CanvasParentKey {
  uint64_t canvas;
  uint64_t parent;
  float scale;
};

// Calibrator 5: the texture-rect draws' full arguments,
// and the new texture hooks' arguments.
struct TextureRectKey {
  uint64_t item;
  Rect2 rect;
  uint64_t texture;
  Color modulate;
  bool tile;
  bool transpose;
};

struct TextureRectRegionKey {
  uint64_t item;
  Rect2 rect;
  uint64_t texture;
  Rect2 source;
  Color modulate;
  bool transpose;
  bool clip_uv;
};

// the msdf draw's full arguments, in _texture_rect_region's shape plus
// outline_size, px_range and scale.
struct MsdfRectKey {
  uint64_t item;
  Rect2 rect;
  uint64_t texture;
  Rect2 source;
  Color modulate;
  int32_t outline_size;
  float px_range;
  float scale;
};

struct LcdRectKey {
  uint64_t item;
  Rect2 rect;
  uint64_t texture;
  Rect2 source;
  Color modulate;
};

struct ChannelKey {
  uint64_t canvas_texture;
  int64_t channel;
  uint64_t texture;
};

// Calibrator 7: canvas_item_add_animation_slice's four doubles, narrowed to
// float32 for the capture log -- the op is permanently typed unsupported (D16), so nothing needs
// it bit-exact.
struct AnimationSliceKey {
  uint64_t item;
  float animation_length;
  float slice_begin;
  float slice_end;
  float offset;
};

// Calibrator 8: the two new multi-field identities. Neither carries the
// decoded name/value counters.json must never show (Q2) -- only the RIDs and plain scalars every
// other optional hook's capture log already carries.
struct ShaderDefaultTextureKey {
  uint64_t shader;
  uint64_t texture;
  int32_t index;
};

struct MaterialShaderKey {
  uint64_t material;
  uint64_t shader;
};

extern std::vector<RectCapture> g_rects;
extern std::vector<PolygonCapture> g_polygons;
extern std::vector<ImageCapture> g_creates;
extern std::vector<ImageCapture> g_updates;
extern Log<GeometryEntry> g_triangle_arrays;
extern Log<GeometryEntry> g_primitives;
extern Log<GeometryEntry> g_polylines;
extern Log<PodEntry<NinePatchKey>> g_nine_patches;
extern Log<PodEntry<LineKey>> g_lines;
extern Log<PodEntry<CircleKey>> g_circles;
extern Log<PodEntry<ItemTransformKey>> g_add_set_transforms;
extern Log<PodEntry<ItemTransformKey>> g_set_transforms;
extern Log<PodEntry<ItemColorKey>> g_set_modulates;
extern Log<PodEntry<AddMeshKey>> g_add_meshes;
extern Log<PodEntry<RidTripleKey>> g_add_multimeshes;
extern Log<PodEntry<RidTripleKey>> g_canvas_item_creates;
extern Log<PodEntry<RidTripleKey>> g_canvas_item_clears;
extern Log<PodEntry<RidTripleKey>> g_set_materials;
extern Log<PodEntry<RidTripleKey>> g_mesh_creates;
extern Log<PodEntry<MeshSurfaceKey>> g_mesh_surfaces;
extern Log<PodEntry<RegionKey>> g_vertex_regions;
extern Log<PodEntry<RegionKey>> g_attribute_regions;
extern Log<PodEntry<RidTripleKey>> g_mesh_clears;
extern Log<PodEntry<MeshAabbKey>> g_mesh_aabbs;
extern Log<PodEntry<RidTripleKey>> g_shader_creates;
extern Log<PodEntry<RidTripleKey>> g_shader_codes;
extern Log<PodEntry<RidTripleKey>> g_material_params;
extern Log<PodEntry<RidTripleKey>> g_frees;
extern Log<PodEntry<RidTripleKey>> g_viewport_attaches;
extern Log<PodEntry<ViewportCanvasTransformKey>> g_viewport_canvas_transforms;
extern Log<PodEntry<RidTripleKey>> g_canvas_creates;
extern Log<PodEntry<RidTripleKey>> g_set_parents;
extern Log<PodEntry<ItemValueKey>> g_set_visibles;
extern Log<PodEntry<ItemValueKey>> g_set_clips;
extern Log<PodEntry<ItemCustomRectKey>> g_set_custom_rects;
extern Log<PodEntry<ItemColorKey>> g_set_self_modulates;
extern Log<PodEntry<ItemValueKey>> g_set_visibility_layers;
extern Log<PodEntry<ItemValueKey>> g_set_z_indices;
extern Log<PodEntry<ItemValueKey>> g_set_draw_indices;
extern Log<PodEntry<ItemValueKey>> g_set_z_as_relatives;
extern Log<PodEntry<ItemValueKey>> g_set_draw_behinds;
extern Log<PodEntry<TextureRectKey>> g_texture_rects;
extern Log<PodEntry<TextureRectRegionKey>> g_texture_rect_regions;
extern Log<PodEntry<MsdfRectKey>> g_msdf_rects;
extern Log<PodEntry<RidTripleKey>> g_placeholder_creates;
extern Log<PodEntry<RidTripleKey>> g_texture_replaces;
extern Log<PodEntry<ItemValueKey>> g_viewport_texture_filters;
extern Log<PodEntry<ItemValueKey>> g_viewport_texture_repeats;
extern Log<PodEntry<RidTripleKey>> g_canvas_texture_creates;
extern Log<PodEntry<ChannelKey>> g_canvas_texture_channels;
extern Log<PodEntry<ItemValueKey>> g_canvas_texture_filters;
extern Log<PodEntry<ItemValueKey>> g_canvas_texture_repeats;
extern Log<PodEntry<ItemValueKey>> g_item_texture_filters;
extern Log<PodEntry<ItemValueKey>> g_item_texture_repeats;
extern Log<PodEntry<LcdRectKey>> g_lcd_rects;
extern Log<PodEntry<ItemValueKey>> g_clip_ignores;
extern Log<PodEntry<RidTripleKey>> g_mesh_create_from_surfaces_calls;
extern Log<PodEntry<RegionKey>> g_skin_regions, g_index_regions;
extern Log<PodEntry<ItemValueKey>> g_mesh_surface_removes;
extern Log<GeometryEntry> g_multilines;
extern Log<PodEntry<RidTripleKey>> g_add_particles;
extern Log<PodEntry<AnimationSliceKey>> g_animation_slices;
extern Log<PodEntry<RidTripleKey>> g_attach_skeletons;
extern Log<PodEntry<RidTripleKey>> g_shader_create_calls;
extern Log<PodEntry<ShaderDefaultTextureKey>> g_shader_default_textures;
extern Log<PodEntry<RidTripleKey>> g_material_create_calls;
extern Log<PodEntry<MaterialShaderKey>> g_material_create_from_shader_calls;
extern Log<PodEntry<RidTripleKey>> g_material_set_shaders;
extern Log<PodEntry<ItemColorKey>> g_canvas_set_modulates;
extern Log<PodEntry<ItemValueKey>> g_set_use_parent_materials;
extern Log<PodEntry<RidTripleKey>> g_set_instance_shader_parameters;
extern Log<PodEntry<RidTripleKey>> g_canvas_light_attaches;
extern Log<PodEntry<RidTripleKey>> g_viewport_remove_canvases;
extern Log<PodEntry<ViewportTransformKey>> g_viewport_global_canvas_transforms;
extern Log<PodEntry<CanvasStackingKey>> g_canvas_stackings;
extern Log<PodEntry<CanvasItemMirroringKey>> g_canvas_item_mirrorings;
extern Log<PodEntry<CanvasItemRepeatKey>> g_canvas_item_repeats;
extern Log<PodEntry<CanvasParentKey>> g_canvas_set_parents;

template <typename Key>
inline PodEntry<Key> pod(const Key &key) {
  PodEntry<Key> entry;
  std::memcpy(static_cast<void *>(&entry.key), &key, sizeof(Key));
  return entry;
}

inline PodEntry<RidTripleKey> rids(uint64_t a, uint64_t b = 0, uint64_t c = 0) {
  RidTripleKey key;
  zero(&key);
  key.a = a;
  key.b = b;
  key.c = c;
  return pod(key);
}

inline PodEntry<ItemValueKey> item_value(RID item, int64_t value) {
  ItemValueKey key;
  zero(&key);
  key.item = item.id;
  key.value = value;
  return pod(key);
}

extern constinit thread_local bool t_offmain_standby GRC_INITIAL_EXEC_TLS;
void test_arm_access();

inline bool streaming() { return rs::mirror_enabled() && !t_offmain_standby; }

inline rs::Mirror &mirror() { test_arm_access(); return rs::mirror_instance(); }

inline rs2::Xform to_xform(const Transform2D &t) {
  return {t.columns[0].x, t.columns[0].y, t.columns[1].x, t.columns[1].y, t.columns[2].x,
          t.columns[2].y};
}

inline rs2::Color4 to_color(const Color &c) { return {c.r, c.g, c.b, c.a}; }

// Every hooked draw op the wire has no command for: recorded as an unsupported command.
inline void tap_unsupported(RID item, const char *op) {
  if (streaming()) {
    mirror().add_unsupported(item.id, op, current_frame());
  }
}

// render-stream/4: every array argument of an immediate geometry op is
// copied WHOLE here, on the calling thread, through the two-word Vector ABI (CoW-shared, so a
// later caller write cannot change what was copied). counters.json keeps its own 64-element
// truncation; the wire never does.
inline rs2::Point2 to_point(const Point2 &p) { return {p.x, p.y}; }

struct ImageBinds {
  bool resolved = false;
  bool available = false;
  GDExtensionMethodBindPtr get_width = nullptr;
  GDExtensionMethodBindPtr get_height = nullptr;
  GDExtensionMethodBindPtr get_format = nullptr;
  GDExtensionMethodBindPtr get_data_size = nullptr;
  // Gate 2 (G2a): the payload copy also needs has_mipmaps and image_ptr.
  GDExtensionMethodBindPtr has_mipmaps = nullptr;
  bool payload_available = false;
  // G8kw: Resource.duplicate(bool), the copy-on-write duplicate a texture worker reads.
  GDExtensionMethodBindPtr duplicate = nullptr;
  GDExtensionMethodBindPtr texture_2d_get = nullptr;
};

extern ImageBinds g_image_binds;

// What the Image method binds say about a texture argument. A failed read
// leaves that value and every later one at -1, as gate -1's captures did.
struct ImageFacts {
  bool ok = false;  // width, height, format and data size all read
  int64_t width = -1;
  int64_t height = -1;
  int64_t format = -1;
  int64_t data_size = -1;
  bool mipmaps_known = false;
  bool mipmaps = false;
};

ImageFacts read_image(const Ref *image);

struct ResourcePolicy {
  rs::FormatPolicy formats;
  uint64_t max_payload_bytes = rs::kDefaultMaxPayloadBytes;
  bool limit_cached_decodes = false;  // see hooks_set_resource_policy
};

extern ResourcePolicy g_resource_policy;
extern std::thread::id g_main_thread;
extern std::atomic<int> g_texture_workers;
extern std::atomic<uint64_t> g_texture_worker_min_bytes;

inline uint64_t now_ns() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

rs::TapContext tap_context();

inline rs::ResourceLog &resources() { test_arm_access(); return rs::resource_log(); }
inline bool log_active() { return resources().active() && !t_offmain_standby; }

rs::PayloadCopy copy_payload_identity(const ImageFacts &facts, const Ref *image, rs::PayloadPtr *bytes, rs::TextureJobPtr *job, std::shared_ptr<rs::WarmTaskBase> *warm);

// copy_payload_identity, then (TDR) the synchronous body's coding at rest on this same thread, as
// a worker's job ends with it: under GRC_TEXTURE_WORKERS=sync the hook is the worker. A worker's
// prediction carries no bytes yet; its job codes them (run_texture_job). The create and update
// hooks call copy_payload_identity and code after forwarding the call instead.
inline rs::PayloadCopy copy_payload(const ImageFacts &facts, const Ref *image, rs::PayloadPtr *bytes,
                             rs::TextureJobPtr *job,
                             std::shared_ptr<rs::WarmTaskBase> *warm = nullptr) {
  rs::PayloadCopy copy = copy_payload_identity(facts, image, bytes, job, warm);
  rs::rest_payloads(&copy, bytes, false);
  return copy;
}

bool omitted(const char *op);
// canvas2d: what the armed and lean global shader parameter hooks record, after forwarding the call.
void record_global_shader_call(rs::GlobalShaderCall call, const void *name, int32_t type,
                               const void *value, bool armed);
extern std::mutex g_texture_order;
extern std::atomic<uint32_t> g_test_inflight_delay_ms;
extern std::atomic<uint32_t> g_test_materialize_delay_ms;
extern std::mutex g_test_reader_mutex;
extern uint64_t g_test_released_generation;
#if SCENEWIRE_DEV_PATHS
extern std::map<uint64_t, uint64_t> g_test_readers_after_release;
void test_reader_evidence();
#endif
bool test_reader_delay(uint32_t ms, std::unique_lock<std::mutex> *guard);

// --- mesh payload copy at the hook ---------------
//
// mesh_add_surface and mesh_create_from_surfaces copy every buffer of the SurfaceData, exactly as
// texture_2d_create copies an Image's bytes. Unlike a texture, a region update only ever carries
// the changed bytes (`p_data` at `offset`): the dummy renderer discards region updates entirely
// (rs-gate5-geometry-engine-facts), so the hook's own retained copy of each surface's whole
// buffers -- kept here, one entry per mesh RID the hook has seen created or added to, in creation
// order -- is the only place a region update's result exists on a headless host. A refused
// surface keeps its descriptive fields but no bytes: nothing will ever re-hash it (a region
// update on it is "version + 1 only").
struct MeshSurfaceBuffer {
  bool ok = false;
  int32_t primitive = -1;
  uint64_t format = 0;
  uint32_t vertex_count = 0;
  uint32_t index_count = 0;
  // The surface's own AABB and uv_scale, fixed at creation (D8: region updates never move the
  // AABB) and needed again to re-encode the GRM1 geometry block after a region update.
  AABB aabb{};
  Vector4 uv_scale{};
  std::vector<uint8_t> vertex_data, attribute_data, skin_data, index_data;
  // A converted surface (rs_mesh_payload.h): the engine's own format, from which region updates
  // take the engine's strides and buffer sizes; `format`, `aabb` and the buffers are the converted
  // surface's. 0 otherwise.
  uint64_t source_format = 0;
  // HC3: where vertex_data starts in the surface's GRM1 payload (magic, meta length, meta and the
  // 40-byte geometry block before it), so a region update names its bytes in the mirror's copy.
  size_t payload_data_offset = 0;
};

extern rs::RidMap<std::vector<MeshSurfaceBuffer>> g_mesh_buffers;
extern std::atomic<uint64_t> g_mesh_region_rehashes;

// Classifies and, when ok, copies and hashes one SurfaceData-shaped pointer. `copy_ns`/`hash_ns`
// time the GRM1 encode and the SHA-256 separately, as copy_payload does for textures. Nothing is
// copied or hashed for a refused surface (D7) or one over GRC_RESOURCE_MAX_PAYLOAD_BYTES. Since
// G5e the encoded payload is handed back in `payload` (null unless ok): the mirror's mesh table
// keeps it, shared, never copied again.
// The fields copy_mesh_surface reads, whether from the engine's SurfaceData (a hook argument) or
// from a mesh_get_surface read-back (G8r adoption): the same classification, encode and hash.
struct SurfaceView {
  int32_t primitive = 0;
  uint64_t format = 0;
  uint32_t vertex_count = 0;
  uint32_t index_count = 0;
  AABB aabb{};
  Vector4 uv_scale{};
  const uint8_t *vertex = nullptr;
  size_t vertex_bytes = 0;
  const uint8_t *attribute = nullptr;
  size_t attribute_bytes = 0;
  const uint8_t *skin = nullptr;
  size_t skin_bytes = 0;
  const uint8_t *index = nullptr;
  size_t index_bytes = 0;
  int64_t blend_shape_bytes = 0;
};

rs::ShaderCopy copy_shader_code_text(const std::string &code, uint64_t t0, rs::PayloadPtr *payload_out);
extern constinit thread_local bool t_internal;
extern constinit thread_local bool t_reload_scope GRC_INITIAL_EXEC_TLS;
extern uint64_t g_reload_temps[4];
extern std::size_t g_reload_temp_count;
extern uint64_t g_reload_creates;
extern uint64_t g_reload_frees;
extern uint64_t g_reload_extra;
extern constinit thread_local unsigned t_test_counted_depth GRC_INITIAL_EXEC_TLS;
extern std::atomic<uint64_t> g_test_uncounted_accesses;
extern std::atomic<uint64_t> g_test_held_free;
extern std::atomic<uint32_t> g_test_admission_delay_ms;
extern bool g_test_hot_view_off;
extern bool g_test_admission_probe;
extern std::atomic<std::uint64_t> g_internal_any;
// The common path avoids dynamic-library TLS lookup. A thread increments before setting its
// flag and decrements after clearing it, so its own internal calls always see a nonzero count.
// Calls on other threads retain their old per-thread decision. No lock or TLS-model change.
inline bool internal_work() {
  return g_internal_any.load(std::memory_order_relaxed) != 0 && t_internal;
}

extern constinit thread_local std::string *t_internal_code;
extern constinit thread_local uint64_t *t_internal_rid;
extern std::mutex g_array_params_mutex;
extern std::map<std::string, std::map<std::string, uint64_t>> g_array_params;
rs::MaterialParamCopy describe_material_param(const rs::DecodedParam &decoded, uint64_t decode_ns);
rs::MaterialParamCopy decode_material_param(const void *value_ptr, rs::DecodedParam *decoded_out);

struct CacheNote {
  rs::PayloadCopy copy;
  rs::TextureJobPtr job;
};

extern std::mutex g_cache_mutex;
extern std::map<uint64_t, CacheNote> g_cache_notes;
extern std::vector<std::pair<uint64_t, std::string>> g_set_path_calls;
extern std::vector<uint64_t> g_cache_pending;
extern bool g_path_hook_records;

void scenario_note(uint64_t instance, uint64_t scenario);  // VS2, defined below

extern std::atomic<uint64_t> g_canvas_group_mode_invalid;
extern std::atomic<uint64_t> g_viewport_view_count_other;
extern std::atomic<uint64_t> g_particle_residual_nonzero;

// "Hooks layer adjacency": the last viewport_get_texture on this thread, consumed (cleared) by the
// next texture_proxy_create/_update on it. Viewport's constructor makes its default ViewportTexture
// as viewport_get_texture(V) immediately followed by texture_proxy_create(that result); on the dummy
// renderer the result is RID(), so this adjacency is the only way to bind it headless.
struct PendingViewportTexture {
  uint64_t viewport = 0;
  uint64_t rt = 0;
  uint64_t seq = 0;
};
extern constinit thread_local PendingViewportTexture t_vp_pending GRC_INITIAL_EXEC_TLS;

// Called right after bump(), so t_hook_seq is this hook's own sequence number.
inline uint64_t take_adjacent_viewport(uint64_t base) {
  const PendingViewportTexture pending = t_vp_pending;
  t_vp_pending = PendingViewportTexture();
  if (g_viewport_no_adjacency || pending.viewport == 0) return 0;
  return pending.seq + 1 == t_hook_seq && pending.rt == base ? pending.viewport : 0;
}

extern std::mutex g_scenario_mutex;
extern std::unordered_map<uint64_t, uint64_t> g_instance_scenario;
extern std::unordered_map<uint64_t, uint32_t> g_scenario_instances;

// Particles hooks pass the call through first. particles_create then applies the RID shim.
// Each hook records the call in the mirror and, with the hook log open, writes a `kind: "particles"`
// line with the mirror's verdict.
// counters.json counts every call (`counts`) and, under `captured.particles`, how many the mirror
// saw, accepted and changed.

using PtOp = rs::Mirror::ParticlesOp;

inline std::array<float, 12> xform3_floats(const Transform3D &t) {
  // The wire's Transform3D order: basis.rows[0..2] (xyz each), then origin.
  const float *b = t.basis;
  return {b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], t.origin.x, t.origin.y,
          t.origin.z};
}

struct HookSpec {
  HookId id;
  const char *name;  // record slot key == RenderingServer method name
  void *hook;
};

template <typename F>
inline void *as_ptr(F *function) {
  return reinterpret_cast<void *>(function);
}

void *lean_hook(HookId id);

// All installed slots share attachment admission, including standby and internal calls.
template <HookId Id, auto Hook> struct AttachmentThunk;
template <HookId Id, typename R, typename... Args, R (*Hook)(Args...)>
struct AttachmentThunk<Id, Hook> {
  static R call(Args... args) {
    g_hook_entries.fetch_add(1, std::memory_order_relaxed);
    HookAdmission::Reader reader(g_attachment_admission);
    if (!reader) {
      // A delayed dispatch through an attached table must still retain unreadable state.
      if (void *lean = lean_hook(Id))
        return reinterpret_cast<R (*)(Args...)>(lean)(std::forward<Args>(args)...);
      return original<R (*)(Args...)>(Id)(std::forward<Args>(args)...);
    }
    return Hook(std::forward<Args>(args)...);
  }
};

// kSpecs reads each hook's thunk through thunk_ptr: the piece that defines the hook defines its
// specialization, so the thunk is instantiated there and can inline the piece-local hook. The
// visibility pragma does not reach explicit specializations, so the template carries it.
template <HookId Id> __attribute__((visibility("hidden"))) void *thunk_ptr();
template <> void *thunk_ptr<kAddRect>();
template <> void *thunk_ptr<kAddTextureRect>();
template <> void *thunk_ptr<kAddTextureRectRegion>();
template <> void *thunk_ptr<kAddMsdfTextureRectRegion>();
template <> void *thunk_ptr<kAddPolygon>();
template <> void *thunk_ptr<kTexture2dCreate>();
template <> void *thunk_ptr<kTexture2dUpdate>();
template <> void *thunk_ptr<kFree>();
template <> void *thunk_ptr<kAddTriangleArray>();
template <> void *thunk_ptr<kAddMesh>();
template <> void *thunk_ptr<kAddMultimesh>();
template <> void *thunk_ptr<kAddNinePatch>();
template <> void *thunk_ptr<kAddPrimitive>();
template <> void *thunk_ptr<kAddLine>();
template <> void *thunk_ptr<kAddPolyline>();
template <> void *thunk_ptr<kAddCircle>();
template <> void *thunk_ptr<kAddSetTransform>();
template <> void *thunk_ptr<kSetTransform>();
template <> void *thunk_ptr<kSetModulate>();
template <> void *thunk_ptr<kCanvasItemCreate>();
template <> void *thunk_ptr<kCanvasItemClear>();
template <> void *thunk_ptr<kSetMaterial>();
template <> void *thunk_ptr<kLightCreate>();
template <> void *thunk_ptr<kLightMode>();
template <> void *thunk_ptr<kLightEnabled>();
template <> void *thunk_ptr<kLightScale>();
template <> void *thunk_ptr<kLightTransform>();
template <> void *thunk_ptr<kLightTexture>();
template <> void *thunk_ptr<kLightOffset>();
template <> void *thunk_ptr<kLightColor>();
template <> void *thunk_ptr<kLightHeight>();
template <> void *thunk_ptr<kLightEnergy>();
template <> void *thunk_ptr<kLightZRange>();
template <> void *thunk_ptr<kLightLayerRange>();
template <> void *thunk_ptr<kLightItemMask>();
template <> void *thunk_ptr<kLightBlend>();
template <> void *thunk_ptr<kLightShadow>();
template <> void *thunk_ptr<kItemLightMask>();
template <> void *thunk_ptr<kSkeletonCreate>();
template <> void *thunk_ptr<kSkeletonAllocate>();
template <> void *thunk_ptr<kSkeletonBone>();
template <> void *thunk_ptr<kSkeletonBase>();
template <> void *thunk_ptr<kSkeletonBatch>();
template <> void *thunk_ptr<kMeshCreate>();
template <> void *thunk_ptr<kMeshAddSurface>();
template <> void *thunk_ptr<kMeshUpdateVertexRegion>();
template <> void *thunk_ptr<kMeshUpdateAttributeRegion>();
template <> void *thunk_ptr<kMeshClear>();
template <> void *thunk_ptr<kMeshSetCustomAabb>();
template <> void *thunk_ptr<kShaderCreateFromCode>();
template <> void *thunk_ptr<kShaderSetCode>();
template <> void *thunk_ptr<kMaterialSetParam>();
template <> void *thunk_ptr<kViewportAttachCanvas>();
template <> void *thunk_ptr<kViewportSetCanvasTransform>();
template <> void *thunk_ptr<kCanvasCreate>();
template <> void *thunk_ptr<kSetParent>();
template <> void *thunk_ptr<kSetVisible>();
template <> void *thunk_ptr<kSetClip>();
template <> void *thunk_ptr<kSetCustomRect>();
template <> void *thunk_ptr<kSetSelfModulate>();
template <> void *thunk_ptr<kSetVisibilityLayer>();
template <> void *thunk_ptr<kSetZIndex>();
template <> void *thunk_ptr<kSetDrawIndex>();
template <> void *thunk_ptr<kSetZAsRelative>();
template <> void *thunk_ptr<kSetDrawBehindParent>();
template <> void *thunk_ptr<kTexture2dPlaceholderCreate>();
template <> void *thunk_ptr<kTextureReplace>();
template <> void *thunk_ptr<kViewportSetDefaultTextureFilter>();
template <> void *thunk_ptr<kViewportSetDefaultTextureRepeat>();
template <> void *thunk_ptr<kCanvasTextureCreate>();
template <> void *thunk_ptr<kCanvasTextureSetShadingParameters>();
template <> void *thunk_ptr<kCanvasTextureSetChannel>();
template <> void *thunk_ptr<kCanvasTextureSetTextureFilter>();
template <> void *thunk_ptr<kCanvasTextureSetTextureRepeat>();
template <> void *thunk_ptr<kSetDefaultTextureFilter>();
template <> void *thunk_ptr<kSetDefaultTextureRepeat>();
template <> void *thunk_ptr<kAddLcdTextureRectRegion>();
template <> void *thunk_ptr<kAddClipIgnore>();
template <> void *thunk_ptr<kMeshCreateFromSurfaces>();
template <> void *thunk_ptr<kMeshUpdateSkinRegion>();
template <> void *thunk_ptr<kMeshUpdateIndexRegion>();
template <> void *thunk_ptr<kMeshSurfaceRemove>();
template <> void *thunk_ptr<kAddMultiline>();
template <> void *thunk_ptr<kAddParticles>();
template <> void *thunk_ptr<kAddAnimationSlice>();
template <> void *thunk_ptr<kAttachSkeleton>();
template <> void *thunk_ptr<kShaderCreate>();
template <> void *thunk_ptr<kShaderSetDefaultTextureParameter>();
template <> void *thunk_ptr<kMaterialCreate>();
template <> void *thunk_ptr<kMaterialCreateFromShader>();
template <> void *thunk_ptr<kMaterialSetNextPass>();
template <> void *thunk_ptr<kMaterialSetRenderPriority>();
template <> void *thunk_ptr<kMaterialSetShader>();
template <> void *thunk_ptr<kSetCanvasModulate>();
template <> void *thunk_ptr<kSetUseParentMaterial>();
template <> void *thunk_ptr<kSetInstanceShaderParameter>();
template <> void *thunk_ptr<kCanvasLightAttachToCanvas>();
template <> void *thunk_ptr<kViewportRemoveCanvas>();
template <> void *thunk_ptr<kViewportSetGlobalCanvasTransform>();
template <> void *thunk_ptr<kViewportSetCanvasStacking>();
template <> void *thunk_ptr<kCanvasSetItemMirroring>();
template <> void *thunk_ptr<kCanvasSetItemRepeat>();
template <> void *thunk_ptr<kCanvasSetParent>();
template <> void *thunk_ptr<kTextureSetPath>();
template <> void *thunk_ptr<kSetCopyToBackbuffer>();
template <> void *thunk_ptr<kSetCanvasGroupMode>();
template <> void *thunk_ptr<kDraw>();
template <> void *thunk_ptr<kSync>();
template <> void *thunk_ptr<kMultimeshCreate>();
template <> void *thunk_ptr<kMultimeshAllocateData>();
template <> void *thunk_ptr<kMultimeshSetMesh>();
template <> void *thunk_ptr<kMultimeshInstanceSetTransform>();
template <> void *thunk_ptr<kMultimeshInstanceSetTransform2d>();
template <> void *thunk_ptr<kMultimeshInstanceSetColor>();
template <> void *thunk_ptr<kMultimeshInstanceSetCustomData>();
template <> void *thunk_ptr<kMultimeshSetCustomAabb>();
template <> void *thunk_ptr<kMultimeshSetBuffer>();
template <> void *thunk_ptr<kMultimeshSetBufferInterpolated>();
template <> void *thunk_ptr<kMultimeshSetPhysicsInterpolated>();
template <> void *thunk_ptr<kMultimeshSetVisibleInstances>();
template <> void *thunk_ptr<kParticlesCreate>();
template <> void *thunk_ptr<kParticlesSetMode>();
template <> void *thunk_ptr<kParticlesSetEmitting>();
template <> void *thunk_ptr<kParticlesSetAmount>();
template <> void *thunk_ptr<kParticlesSetAmountRatio>();
template <> void *thunk_ptr<kParticlesSetLifetime>();
template <> void *thunk_ptr<kParticlesSetOneShot>();
template <> void *thunk_ptr<kParticlesSetPreProcessTime>();
template <> void *thunk_ptr<kParticlesRequestProcessTime>();
template <> void *thunk_ptr<kParticlesSetExplosivenessRatio>();
template <> void *thunk_ptr<kParticlesSetRandomnessRatio>();
template <> void *thunk_ptr<kParticlesSetCustomAabb>();
template <> void *thunk_ptr<kParticlesSetSpeedScale>();
template <> void *thunk_ptr<kParticlesSetUseLocalCoordinates>();
template <> void *thunk_ptr<kParticlesSetProcessMaterial>();
template <> void *thunk_ptr<kParticlesSetFixedFps>();
template <> void *thunk_ptr<kParticlesSetInterpolate>();
template <> void *thunk_ptr<kParticlesSetFractionalDelta>();
template <> void *thunk_ptr<kParticlesSetCollisionBaseSize>();
template <> void *thunk_ptr<kParticlesSetSeed>();
template <> void *thunk_ptr<kParticlesSetTransformAlign>();
template <> void *thunk_ptr<kParticlesSetTrails>();
template <> void *thunk_ptr<kParticlesSetTrailBindPoses>();
template <> void *thunk_ptr<kParticlesRequestProcess>();
template <> void *thunk_ptr<kParticlesRestart>();
template <> void *thunk_ptr<kParticlesSetSubemitter>();
template <> void *thunk_ptr<kParticlesEmit>();
template <> void *thunk_ptr<kParticlesSetDrawOrder>();
template <> void *thunk_ptr<kParticlesSetDrawPasses>();
template <> void *thunk_ptr<kParticlesSetDrawPassMesh>();
template <> void *thunk_ptr<kParticlesSetEmissionTransform>();
template <> void *thunk_ptr<kParticlesSetEmitterVelocity>();
template <> void *thunk_ptr<kParticlesSetInterpToEnd>();
template <> void *thunk_ptr<kSetUseIdentityTransform>();
template <> void *thunk_ptr<kTextureSetSizeOverride>();
template <> void *thunk_ptr<kTextureProxyCreate>();
template <> void *thunk_ptr<kTextureProxyUpdate>();
template <> void *thunk_ptr<kViewportCreate>();
template <> void *thunk_ptr<kViewportSetSize>();
template <> void *thunk_ptr<kViewportSetActive>();
template <> void *thunk_ptr<kViewportSetParentViewport>();
template <> void *thunk_ptr<kViewportSetCanvasCullMask>();
template <> void *thunk_ptr<kViewportSetUpdateMode>();
template <> void *thunk_ptr<kViewportSetClearMode>();
template <> void *thunk_ptr<kViewportGetTexture>();
template <> void *thunk_ptr<kViewportSetDisable3d>();
template <> void *thunk_ptr<kViewportSetDisable2d>();
template <> void *thunk_ptr<kViewportAttachCamera>();
template <> void *thunk_ptr<kViewportSetScenario>();
template <> void *thunk_ptr<kViewportSetTransparentBackground>();
template <> void *thunk_ptr<kViewportSetUseHdr2d>();
template <> void *thunk_ptr<kViewportSetSnap2dTransformsToPixel>();
template <> void *thunk_ptr<kViewportSetSnap2dVerticesToPixel>();
template <> void *thunk_ptr<kViewportSetMsaa2d>();
template <> void *thunk_ptr<kInstanceSetScenario>();
template <> void *thunk_ptr<kGlobalShaderParameterAdd>();
template <> void *thunk_ptr<kGlobalShaderParameterRemove>();
template <> void *thunk_ptr<kGlobalShaderParameterSet>();
template <> void *thunk_ptr<kGlobalShaderParameterSetOverride>();
// The thunks for the signatures the engine profile selects over the kSpecs ones.
void *add_rect_no_aa_thunk();
void *add_circle_no_aa_thunk();
void *add_multiline_no_aa_thunk();
void *multimesh_allocate_data_direct_thunk();
void *mesh_add_compact_surface_thunk();
void *mesh_create_from_compact_surfaces_thunk();
void *viewport_set_size_views_thunk();
void *particles_request_process_time_residual_thunk();

// The definition infers the bound so its completeness check can catch a missing entry.
extern const HookSpec kSpecs[];
#ifndef GRC_HOOKS_INFER_SPEC_COUNT
extern const HookSpec kSpecs[kHookCount];
#endif
}  // namespace hooks_impl

using namespace hooks_impl;

}  // namespace grc

#pragma GCC visibility pop
