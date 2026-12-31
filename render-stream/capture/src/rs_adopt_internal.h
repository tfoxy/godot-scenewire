#pragma once

#include "rs_platform.h"
#include "rs_adopt.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_set>

#include "abi.h"
#include "hooks.h"
#include "iface.h"
#include "engine_profile.h"
#include "rs_evict.h"
#include "rs_item_meta.h"
#include "rs_mirror.h"
#include "rs_registry.h"
#include "rs_canvas_texture_resolver.h"
#include "rs_texture_release.h"
#include "rs_rid_map.h"
#include "rs_shader_payload.h"
#include "rs_texture_payload.h"
#include "rs_variant.h"

#pragma GCC visibility push(hidden)

namespace grc {
namespace rs {
namespace rs_adopt_impl {

void apply_adopted_item(Mirror &mirror, const AdoptedItem &item, AdoptSabotage sabotage, std::uint64_t frame, AdoptStats *stats);

// Method hashes from `godot --dump-extension-api` of Godot 4.5.1 (4.5.1.stable.official.
// f62fdbde1), as rs_root_query.cpp. A hash that does not match the running engine makes
// classdb_get_method_bind return null, and the stream refuses `adopt-unavailable` before arming
// anything. ptrcall encodes every integer and enum as int64, a bool as uint8, a float as double.
// `_top_level_raise_self` is bound (canvas_item.cpp:1297) but omitted from the dump (a leading
// underscore); a method's hash covers only its signature, so it is queue_redraw's (void, no
// arguments, non-const).
struct BindSpec {
  const char *cls;
  const char *method;
  std::int64_t hash;
};

enum BindId : int {
  kEngineGetMainLoop,
  kEngineGetProcessFrames,
  kOsGetMainThreadId,
  kOsGetThreadCallerId,
  kSceneTreeGetRoot,
  kNodeGetChildCount,
  kNodeGetChild,
  kNodeGetIndex,
  kNodeGetParent,
  kNodeGetViewport,
  kNodeIsInsideTree,
  kObjectGetInstanceId,
  kViewportGetViewportRid,
  kViewportFindWorld2d,
  kWorld2dGetCanvas,
  kItemGetCanvasItem,
  kItemIsVisibleInTree,
  kItemIsTopLevel,
  kItemGetModulate,
  kItemGetSelfModulate,
  kItemGetZIndex,
  kItemIsZRelative,
  kItemIsBehind,
  kItemGetTransform,
  kItemGetCanvas,
  kItemGetMaterial,
  kItemGetUseParentMaterial,
  kItemGetVisibilityLayer,
  kItemGetLightMask,
  kItemGetTextureFilter,
  kItemGetTextureRepeat,
  kItemQueueRedraw,
  kItemTopLevelRaiseSelf,
  kLayerGetCanvas,
  kLayerGetLayer,
  kLayerGetTransform,
  kLayerIsFollowingViewport,
  kLayerGetFollowViewportScale,
  kLayerGetCustomViewport,
  kModulateGetColor,
  kResourceGetRid,
  kParallaxLayerGetMirroring,
  kNode2dGetScale,
  kParallax2dGetRepeatSize,
  kParallax2dGetRepeatTimes,
  // CG1.
  kItemGetClipChildrenMode,
  kCanvasGroupGetClearMargin,
  kCanvasGroupGetFitMargin,
  kCanvasGroupIsUsingMipmaps,
  kBackBufferCopyGetCopyMode,
  kBackBufferCopyGetRect,
  // UIT.
  kCpuParticles2dGetUseLocalCoordinates,
  // G8r: lazy resource adoption (D6, D7).
  kRsTexture2dGet,
  kRsTextureGetPath,
  kRsMeshGetSurfaceCount,
  kRsMeshGetSurface,
  kRsMeshGetCustomAabb,
  // PM9 (late-arm multimesh adoption): the multimesh buffer read-back (LAR2: the allocation, mesh,
  // visible count and custom AABB come from the registry).
  kRsMultimeshGetBuffer,
  kRsMultimeshGetVisibleInstances,
  kRsMultimeshGetCustomAabb,
  kRsShaderGetCode,
  kRsShaderGetParameterList,
  kRsShaderGetDefaultTexture,
  kRsMaterialGetParam,
  kRsParticlesGetEmitting,
  kRsParticlesRestart,
  // PM9 (late-arm canvas texture adoption): the CanvasTexture resource's getters.
  kCtexGetDiffuseTexture,
  kCtexGetNormalTexture,
  kCtexGetSpecularTexture,
  kCtexGetTextureFilter,
  kCtexGetTextureRepeat,
  kTsmGetPrimaryInterface,
  kTsFontGetSizeCacheList,
  kTsFontGetTextureCount,
  kTsFontGetTextureImage,
  kTsFontGetGlyphList,
  kTsFontGetGlyphTextureIdx,
  kTsFontGetGlyphTextureRid,
  kThemeDbGetFallbackFont,
  kThemeDbGetDefaultTheme,
  kThemeDbGetProjectTheme,
  kThemeGetDefaultFont,
  kFontGetRids,
  kLoaderListDirectory,
  kLoaderExtensions,
  kDirOpen,
  kDirBegin,
  kDirNext,
  kDirIsDir,
  kDirEnd,
  kDirHidden,
  kDirNavigational,
  kLoaderHasCached,
  kLoaderGetCachedRef,
  kImageGetWidth,
  kImageGetHeight,
  kImageGetFormat,
  kImageHasMipmaps,
  // G8m: pre-arm materials and shaders (D11, D12).
  kShaderGetCode,
  kShaderSetCode,
  kShaderGetDefaultTextureParameter,
  kShaderMaterialGetShader,
  kShaderMaterialGetShaderParameter,
  kCimGetBlendMode,
  kCimGetLightMode,
  kCimGetParticlesAnimation,
  kCimGetParticlesAnimHFrames,
  kCimGetParticlesAnimVFrames,
  kCimGetParticlesAnimLoop,
  kResourceGetPath,
  kResourceSetPathCache,
  kObjectConnect,
  kObjectDisconnect,
  kRsCanvasItemGetInstanceShaderParameterList,
  kRsCanvasItemGetInstanceShaderParameter,
  kRsCanvasItemGetInstanceShaderParameterDefault,
  // an item's identity.
  kObjectGetClass,
  kObjectGetScript,
  kObjectHasMeta,
  kObjectGetMeta,
  kNodeGetSceneFilePath,
  kNodeGetOwner,
  kNodeGetPathTo,
  kNodeIsInGroup,
  // item_meta v2's mouse_filter.
  kControlGetMouseFilter,
  kControlGetMouseFilterWithOverride,
  kObjectHasMethod,
  kBindCount,
};

// VS2 (viewport-surfaces-design.md Q3b(3), Q4): the viewport walk's and the node route's binds,
// resolved only when viewports are live (a missing one then refuses `adopt-unavailable`; when not
// live they are never looked up, so an engine without 3D still adopts as before). Same dump as
// kBinds; every one const and read-only. Viewport.get_viewport_rid and find_world_2d,
// World2D.get_canvas, CanvasLayer.get_custom_viewport and Resource.get_rid are kBinds'.
enum VpBindId : int {
  kVpRsGetUpdateMode,
  kVpSubGetSize,
  kVpSubGetClearMode,
  kVpSubGetUpdateMode,
  kVpWindowGetSize,
  kVpWindowIsVisible,
  kVpHasTransparentBg,
  kVpIs3dDisabled,
  kVpGetCanvasCullMask,
  kVpGetDefaultFilter,
  kVpGetDefaultRepeat,
  kVpSnapTransforms,
  kVpSnapVertices,
  kVpGetCanvasTransform,
  kVpGetFinalTransform,
  kVpIsUsingHdr2d,
  kVpGetMsaa2d,
  kVpGetCamera3d,
  kVpFindWorld3d,
  kVpWorld3dGetScenario,
  kVpGetTexture,
  kVpWindowIsEmbedded,
  kVpIsEmbeddingSubwindows,
  kVpRsGetTexture,
  // the node route
  kVpObjectGetPropertyList,
  kVpObjectGet,
  kVpResourceGetLocalScene,
  kVpVtGetViewportPath,
  kVpNodeGetNodeOrNull,
  kVpBindCount,
};

extern GDExtensionMethodBindPtr g_bind[kBindCount];
extern bool g_binds_resolved;
extern void *g_callback_target;
extern GDExtensionMethodBindPtr g_vp_bind[kVpBindCount];
extern bool g_vp_binds_resolved;
extern std::atomic<bool> g_vp_live;
extern std::atomic<bool> g_node_route_live;
extern std::thread::id g_vp_main;
extern std::unordered_map<std::uint64_t, std::uint64_t> g_adopted_rt;

bool render_target_viewport(std::uint64_t rt, std::uint64_t *viewport);
extern std::unordered_map<std::uint64_t, std::uint64_t> g_item_nodes;
extern std::unordered_set<std::uint64_t> g_tag_entered;
extern bool g_tag_no_reentry;
extern std::vector<std::uint64_t> g_walk_material_items;
extern std::mutex g_node_mutex;

inline void ptrcall(BindId id, void *instance, const GDExtensionConstTypePtr *args, void *ret) {
  g_iface.object_method_bind_ptrcall(g_bind[id], instance, args, ret);
}

// A missing cache API leaves the caller's empty Ref untouched.
inline void cached_ref(void *loader, const GDExtensionConstTypePtr *args, void *ret) {
  if (g_bind[kLoaderGetCachedRef]) ptrcall(kLoaderGetCachedRef, loader, args, ret);
}

inline void vp_ptrcall(VpBindId id, void *instance, const GDExtensionConstTypePtr *args, void *ret) {
  g_iface.object_method_bind_ptrcall(g_vp_bind[id], instance, args, ret);
}

inline std::int64_t get_int(BindId id, void *instance) {
  std::int64_t out = 0;
  ptrcall(id, instance, nullptr, &out);
  return out;
}

inline bool get_bool(BindId id, void *instance) {
  std::uint8_t out = 0;
  ptrcall(id, instance, nullptr, &out);
  return out != 0;
}

inline std::uint64_t get_rid(BindId id, void *instance) {
  std::uint64_t out = 0;
  ptrcall(id, instance, nullptr, &out);
  return out;
}

inline void *get_object(BindId id, void *instance) {
  void *out = nullptr;
  ptrcall(id, instance, nullptr, &out);
  return out;
}

inline std::int64_t child_count(void *node) {
  const std::uint8_t internal = 1;
  const GDExtensionConstTypePtr args[1] = {&internal};
  std::int64_t out = 0;
  ptrcall(kNodeGetChildCount, node, args, &out);
  return out;
}

inline void *child_at(void *node, std::int64_t index) {
  const std::uint8_t internal = 1;
  const GDExtensionConstTypePtr args[2] = {&index, &internal};
  void *out = nullptr;
  ptrcall(kNodeGetChild, node, args, &out);
  return out;
}

// Class tags, resolved once per walk (iface.h cast_to builds a StringName per call).
struct Tags {
  void *viewport = nullptr, *canvas_item = nullptr, *canvas_layer = nullptr, *light = nullptr,
       *parallax_layer = nullptr, *parallax2d = nullptr, *canvas_modulate = nullptr,
       *canvas_group = nullptr, *back_buffer_copy = nullptr, *cpu_particles_2d = nullptr,
       *sub_viewport = nullptr, *window = nullptr;  // VS2
  static void *tag(const char *name) {
    StringName n(name);
    return g_iface.classdb_get_class_tag(n.ptr());
  }
  void resolve() {
    viewport = tag("Viewport");
    canvas_item = tag("CanvasItem");
    canvas_layer = tag("CanvasLayer");
    light = tag("Light2D");
    parallax_layer = tag("ParallaxLayer");
    parallax2d = engine_profile().legacy_scene_api ? nullptr : tag("Parallax2D");
    canvas_modulate = tag("CanvasModulate");
    canvas_group = tag("CanvasGroup");
    back_buffer_copy = tag("BackBufferCopy");
    cpu_particles_2d = tag("CPUParticles2D");
    sub_viewport = tag("SubViewport");
    window = tag("Window");
  }
};

inline void *as(void *object, void *tag) {
  return object != nullptr && tag != nullptr ? g_iface.object_cast_to(object, tag) : nullptr;
}

// Which node-class extras read_item reads (AdoptConfig's planned hooks, CG1/UIT).
struct ItemReadOptions {
  bool canvas_group = false;        // CG1: AdoptConfig::canvas_group
  bool copy_to_backbuffer = false;  // CG1: AdoptConfig::copy_to_backbuffer
  bool identity_transform = false;  // UIT: AdoptConfig::identity_transform
  bool light_mask = false;
};

AdoptedItem read_item(void *node, void *item, void *parent_item, std::int32_t parent_filter, std::int32_t parent_repeat, const Tags &tags, const ItemReadOptions &opts);

extern Tags g_item_tags;
extern ItemReadOptions g_item_read;

inline std::uint64_t now_ns() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}

extern constinit thread_local AdoptMaterialStats *g_arm_profile;
using ArmTime = std::uint64_t AdoptMaterialStats::*;
extern constinit thread_local ArmTime g_arm_phase;
extern constinit thread_local std::uint64_t g_arm_since;
extern constinit thread_local std::uint64_t (*g_arm_clock)();

inline void arm_phase(ArmTime phase) {
  const auto now = g_arm_clock();
  if (g_arm_phase) g_arm_profile->*g_arm_phase += now - g_arm_since;
  g_arm_since = now;
  g_arm_phase = phase;
}
struct ArmPhase {
  ArmTime previous = nullptr;
  explicit ArmPhase(ArmTime phase) {
    if (g_arm_profile) { previous = g_arm_phase; arm_phase(phase); }
  }
  void set(ArmTime phase) { if (g_arm_profile) arm_phase(phase); }
  ~ArmPhase() { if (g_arm_profile) arm_phase(previous); }
};

extern std::atomic<bool> g_res_active;
extern std::atomic<bool> g_res_dummy_host;
extern std::atomic<int> g_res_fault;
extern std::thread::id g_res_main;
extern std::mutex g_res_mutex;
extern AdoptResourceStats g_res_stats;
extern ReloadStats g_reload_stats;
extern std::vector<ReloadEntry> g_reload_entries;
extern std::size_t g_reload_entries_dropped;

// the one refused map, RID -> reason, for
// every family adoption refuses (textures, meshes, multimeshes, emitters, process materials; RID
// values are unique across the engine's owners, so one map holds them all). It replaces G8r's
// three sets and PM7's two, with their one rule: cleared at stream begin, erased on free. Under
// g_res_mutex. The typed counters stay per family (AdoptResourceStats, EmitterAdoptStats). The
// residual reader's (item, material) and (material, shader) pairs (g_mat_refused_*) are not RIDs
// and stay with it (M12-M14).
enum class Refusal : std::uint8_t { Texture = 1, Mesh, Multimesh, Particles, ProcessMaterial };
extern RidMap<Refusal> g_refused;
extern std::atomic<std::uint32_t> g_refused_textures;
extern std::vector<RefusalRecord> g_refusal_records;
extern std::uint64_t g_refusal_records_dropped;
extern RefusalCounts g_refusal_counts;

bool is_refused(std::uint64_t rid);

bool refuse(std::uint64_t rid, Refusal why);

extern std::mutex g_queue_mutex;
extern std::vector<std::pair<std::uint64_t, RefKind>> g_queue;
extern RidMap<std::uint8_t> g_queued;
extern std::atomic<bool> g_queue_nonempty;

void queue_offmain(std::uint64_t rid, RefKind ref, bool track_light_pending = false);

extern std::mutex g_stage_mutex;
extern std::deque<std::uint64_t> g_stage_queue;
extern std::unordered_set<std::uint64_t> g_stage_pending;
extern AdoptStageStats g_stage_stats;

extern std::uint64_t (*g_stage_clock)();
extern constinit thread_local std::uint64_t g_stage_current;

inline std::uint64_t stage_now() { return g_stage_clock ? g_stage_clock() : now_ns(); }

bool stage_queue(std::uint64_t rid);

inline bool stage_pending(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  return g_stage_pending.count(rid) != 0;
}

void stage_end();

// One glyph atlas page the census found (D7): its font cache and index.
struct FontPage {
  std::uint64_t font = 0;
  std::int32_t size[2] = {0, 0};  // the cache key font_get_size_cache_list names (size, outline)
  std::int64_t page = 0;
};

enum class CensusKind { Unknown, Font, Compressed, Canvas, Other };
struct CensusPath {
  std::string path;
  CensusKind kind = CensusKind::Unknown;
};
struct Census {
  std::vector<CensusPath> paths;
  bool fonts_validated = false;
  bool built = false;
  bool built_this_arm = false;
  std::vector<FontPage> pages;
  std::unordered_map<std::uint64_t, std::string> compressed;  // RID -> cache path
  std::unordered_map<std::uint64_t, std::string> canvas_textures;  // PM9: CanvasTexture RID -> path
};
extern Census g_census;

extern std::unordered_map<std::uint64_t, TextureProof> g_texture_proofs;
extern std::unordered_set<std::uint64_t> g_canvas_resource_rids;

void remember_texture_proof(std::uint64_t rid, TextureProof proof);

inline TextureProof remembered_texture_proof(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  const auto it = g_texture_proofs.find(rid);
  return it == g_texture_proofs.end() ? TextureProof::Unknown : it->second;
}

bool gl_texture_readback();

TextureProof texture_resource_proof(void *object, std::uint64_t rid);

extern std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> g_texture_draw_items;

std::vector<std::uint64_t> take_draw_items(std::uint64_t rid);

inline AdoptFault fault() { return static_cast<AdoptFault>(g_res_fault.load(std::memory_order_acquire)); }

// A Ref<T> return slot: one pointer, released through ref_set_object.
struct RefSlot {
  void *slot = nullptr;
  RefSlot() = default;
  RefSlot(const RefSlot &) = delete;
  RefSlot &operator=(const RefSlot &) = delete;
  ~RefSlot() {
    if (slot != nullptr) {
      g_iface.ref_set_object(&slot, nullptr);
    }
  }
  void *object() const { return slot != nullptr ? g_iface.ref_get_object(&slot) : nullptr; }
};

extern RidMap<std::unique_ptr<RefSlot>> g_reload_sources;
extern RidMap<WarmEntry> g_warm;
extern std::uint64_t g_warm_insertions;  // warm_put_locked() calls, never reset
// The only way an entry gets into g_warm (with g_res_mutex held): counted for WarmHintCursor.
void warm_put_locked(std::uint64_t rid, WarmEntry entry);
extern WarmStats g_warm_stats;
extern bool g_warm_census_at_warm;

void warm_reset_locked();

// A builtin value (String, Array, Dictionary, a packed array, Variant): default-constructed through
// the engine's own constructor and destroyed through its destructor.
struct Builtin {
  GDExtensionVariantType type;
  alignas(16) unsigned char data[32] = {};
  explicit Builtin(GDExtensionVariantType t) : type(t) {
    const GDExtensionPtrConstructor ctor = g_iface.variant_get_ptr_constructor(type, 0);
    if (ctor != nullptr) {
      ctor(data, nullptr);
    }
  }
  Builtin(const Builtin &) = delete;
  Builtin &operator=(const Builtin &) = delete;
  ~Builtin() {
    const GDExtensionPtrDestructor dtor = g_iface.variant_get_ptr_destructor(type);
    if (dtor != nullptr) {
      dtor(data);
    }
  }
  void *ptr() { return data; }
};

// A String built from UTF-8 (string_new_with_utf8_chars constructs in place).
struct OwnedString {
  alignas(8) unsigned char data[8] = {};
  explicit OwnedString(const std::string &text) {
    g_iface.string_new_with_utf8_chars(data, text.c_str());
  }
  OwnedString(const OwnedString &) = delete;
  OwnedString &operator=(const OwnedString &) = delete;
  ~OwnedString() {
    const GDExtensionPtrDestructor dtor =
        g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING);
    if (dtor != nullptr) {
      dtor(data);
    }
  }
};

// A Variant slot (24 bytes; all zero is NIL), destroyed through variant_destroy.
struct VariantSlot {
  alignas(8) unsigned char data[24] = {};
  TextureProof texture_proof = TextureProof::Unknown;
  VariantSlot() = default;
  VariantSlot(const VariantSlot &) = delete;
  VariantSlot &operator=(const VariantSlot &) = delete;
  ~VariantSlot() { g_iface.variant_destroy(data); }
  GDExtensionVariantType type() const {
    return g_iface.variant_get_type(const_cast<unsigned char *>(data));
  }
};

std::unique_ptr<VariantSlot> server_texture_value(void *resource, std::uint64_t rid);

std::string utf8_of(const void *string);

RefusalRecord refusal_record(std::uint64_t rid, const char *reason);

extern GDExtensionPtrBuiltInMethod g_array_size;
std::int64_t array_size(void *array);

void *text_server(RefSlot *holder);

struct ImageShape {
  std::int64_t width = -1, height = -1, format = -1;
  bool mipmaps = false;
  const std::uint8_t *data = nullptr;
  std::int64_t level0_bytes = -1;
  ImageBytes pixels;
};

ImageShape shape_of(void *image);

// Directory handles survive listing batches; cached Resource references never survive a slice.
struct CensusListing {
  RefSlot ref;
  bool begun = false;
  ~CensusListing() {
    if (begun) ptrcall(kDirEnd, ref.object(), nullptr, nullptr);
  }
};

struct CensusDirectory {
  std::string path;
  int depth = 0;
  bool listed = false;
  std::vector<std::string> names;
  std::size_t cursor = 0;
  std::unique_ptr<CensusListing> listing;
};
struct CensusWalk {
  enum Phase { Themes, Directories, Glyphs, Done } phase = Themes;
  Census result;
  int theme = 0;
  void *loader = nullptr, *font_tag = nullptr, *ctex_tag = nullptr, *canvas_tag = nullptr;
  std::vector<CensusDirectory> stack;
  std::vector<std::uint64_t> fonts;
  std::unordered_set<std::uint64_t> seen;
  std::size_t font = 0;
  std::unique_ptr<Builtin> sizes;
  std::int64_t size = 0, page = 0, pages = 0;
  std::int32_t key[2] = {0, 0};
  std::uint64_t elapsed_ns = 0, slices = 0;
  std::uint64_t slice_max_ns = 0, unit_max_ns = 0;
  std::string unit_max_kind, unit_max_path;
  std::uint32_t unit_max_entries = 0;
  std::uint32_t imported_hits = 0;
  bool listing_ready = false, resumable = false;
  std::unordered_set<std::string> extensions;
};
extern CensusWalk g_census_walk;
extern std::atomic<bool> g_census_wanted;

bool census_step_locked(std::uint64_t deadline, std::uint64_t (*clock)());

inline void build_census() { census_step_locked(UINT64_MAX, now_ns); }

bool census_compressed_at_reference(std::uint64_t rid);

void revalidate_census_fonts();

void materialize_texture(std::uint64_t rid, TextureProof proof = TextureProof::Unknown);  // forward
void *node_of(std::uint64_t item_rid);  // forward (defined in the G8m section, below)

// Reload-only binds are optional: their absence refuses candidates, never adoption itself.
enum ReloadBind { kReloadLoad, kReloadLoadPath, kReloadWidth, kReloadHeight,
                  kReloadSetData, kReloadDataSize, kReloadBindCount };

extern GDExtensionMethodBindPtr g_reload_bind[kReloadBindCount];

extern GDExtensionPtrBuiltInMethod g_reload_bytes_resize;
extern GDExtensionInterfacePackedByteArrayOperatorIndex g_reload_bytes_index;

bool reload_binds_ready();

inline Shape reload_shape(const ImageShape &s) { return {s.width, s.height, s.format, s.mipmaps}; }

void reload_refuse(ReloadEntry entry, ReloadRefusal code, const std::string &why);

void reload_one(ReloadEntry entry, const void *path, bool check_mipmaps, bool check_format);

// LAR1 (design R4; M9 folded in): the texture family's dispatch (materialize's RefKind::Texture,
// every CanvasTexture's channels). A RID the mirror already knows, or one this stream refused, is
// never read back again; otherwise it dispatches on the kind the registry recorded -- a
// CanvasTexture from its recorded channels, anything else through the texture read-back. Main
// thread (materialize queues an off-main reference).
void materialize_texture(std::uint64_t rid, TextureProof proof);

void dict_get(void *dict, const char *key, VariantSlot *out);

template <typename T>
inline bool variant_as(VariantSlot *v, GDExtensionVariantType type, T *out) {
  if (v->type() != type) {
    return false;
  }
  g_iface.get_variant_to_type_constructor(type)(out, v->data);
  return true;
}

void adopt_mesh_locked_out(std::uint64_t rid);

}  // namespace rs_adopt_impl

void adopt_emitters_reset();                  // PM7, below

namespace rs_adopt_impl {
}  // namespace rs_adopt_impl

void adopt_emitters_forget(std::uint64_t rid);  // PM7, below

namespace rs_adopt_impl {

extern std::set<std::pair<std::uint64_t, std::uint64_t>> g_mat_refused_items;
extern std::set<std::pair<std::uint64_t, std::uint64_t>> g_mat_refused_shaders;
extern std::map<int, std::uint64_t> g_cim_synthetic;

struct MatTags {
  void *canvas_item = nullptr, *shader_material = nullptr, *cim = nullptr, *resource = nullptr,
       *control = nullptr;  // ID3
  void resolve() {
    control = Tags::tag("Control");
    canvas_item = Tags::tag("CanvasItem");
    shader_material = Tags::tag("ShaderMaterial");
    cim = Tags::tag("CanvasItemMaterial");
    resource = Tags::tag("Resource");
  }
};
extern MatTags g_mat_tags;

extern std::atomic<bool> g_tag_active;
extern bool g_tag_before_ready;
void tag_resolve_early(std::uint64_t rid);

extern bool g_node_added_connected;

// Attachment-local snapshots. Detached setters have no value tap, so detach drops these.
// Existing event hooks invalidate descriptors; only the attached parameter hook marks names dirty.
// A default texture and the proof it was adopted with, so a re-arm within the attachment replays
// the same 2D standing (the proof map itself is cleared per arm).
struct DescriptorDefault {
  RegistryDefaultTexture texture;
  TextureProof proof = TextureProof::Unknown;
};
struct ShaderDescriptor {
  std::string code;
  bool refused = false;
  std::vector<DescriptorDefault> defaults;
};
struct MaterialValues {
  std::uint64_t shader = 0;
  std::vector<std::string> names;
  std::vector<std::shared_ptr<VariantSlot>> values;
  std::set<std::string> dirty;
};
struct ServerParameter {
  std::string name;
  std::int32_t texture_count = 0;
};

extern std::unordered_map<std::uint64_t, ShaderDescriptor> g_shader_descriptors;
extern std::unordered_map<std::uint64_t, std::vector<ServerParameter>> g_shader_parameters;
extern std::unordered_map<std::uint64_t, MaterialValues> g_material_values;

inline void *scene_tree() {
  void *engine = singleton_object("Engine");
  return engine != nullptr ? cast_to(get_object(kEngineGetMainLoop, engine), "SceneTree") : nullptr;
}

void node_map_connect();

void node_map_prune();

std::string string_of(BindId id, void *object);

bool adopt_material_object(void *material, std::uint64_t rid, bool at_arm);

bool materialize_shader(std::uint64_t rid);

bool adopt_material_registered(std::uint64_t rid, const rs::RegistryMaterial &reg, bool at_arm);

extern std::set<std::uint64_t> g_ppm_unresolved;

extern std::mutex g_pta_mutex;
extern EmitterAdoptStats g_pta_stats;
extern std::multimap<std::uint64_t, std::uint64_t> g_pta_sub_wait;

bool adopt_ppm_registered(std::uint64_t rid, const rs::RegistryMaterial &reg, bool *tried);

void ref_particles(std::uint64_t particles);

extern IdentityQuery g_tag_query;
extern std::vector<std::unique_ptr<StringName>> g_tag_group_names;
extern std::vector<std::unique_ptr<StringName>> g_tag_meta_names;
extern std::unordered_map<std::uint64_t, Identity> g_tag_early;

struct FilterWatch {
  std::uint64_t rid = 0;
  alignas(8) unsigned char callable[16] = {};  // a Callable (CallableCustom, userdata = the RID)
};
extern std::unordered_map<std::uint64_t, FilterWatch> g_filter_watches;

extern std::vector<std::uint64_t> g_filter_changed;
extern std::unordered_set<std::uint64_t> g_filter_queued;

extern std::set<std::array<std::uint64_t, 3>> g_reresolved;

}  // namespace rs_adopt_impl

using namespace rs_adopt_impl;

void adopt_multimesh_locked_out(std::uint64_t rid);
void node_map_disconnect_now();

}  // namespace rs
}  // namespace grc

#pragma GCC visibility pop
