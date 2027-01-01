// RsCore: the native receiver's GDExtension adapter over the shared Rust core.
// C++ over the raw gdextension_interface.h (the capture extension's vendored
// copy, ../../capture/vendor), no godot-cpp.
//
// RsCore (RefCounted) is the core's class, whose methods receiver.gd reaches through
// Object.call() when RS_RECEIVER_CORE=rust (receiver/rs_rust_applier.gd). Each method hands its
// PackedByteArray/String/int arguments to rs-core-capi (rs_core_capi.h) by pointer, then:
//   - turns the core's Variant-tree answer (vt.rs) into the Dictionary/Array/String receiver.gd
//     reads, with ints as ints and keys in insertion order, and
//   - executes the core's RenderingServer call stream (ops.rs) as ptrcalls on the
//     RenderingServer singleton, in order. Every RID it creates goes into a per-kind table at the
//     handle the core chose; the core never sees a RID value.
// GDScript keeps configuration, I/O, evidence and shots.
//
// Nothing here interprets render-stream: the decode, validation, resolve and the applier's
// reconciliation are all the core's.
//
// A second class, RsWebTransport (RefCounted), is one WebTransport connection (rsc_wt_*, over
// rs-wt-client): live messages and resource GETs, forwarded as they are. No method waits for the
// network. Freeing the object joins its network threads, and deinitialisation joins those of the
// objects still alive, so none outlives the library.
//
// RsAudioTrack (RefCounted) is one render-stream-audio/1 track over WebTransport or a WebSocket (rsc_audio_*);
// RsAudioStream (AudioStream) and RsAudioPlayback (AudioStreamPlayback) are its sound for an
// AudioStreamPlayer. The same rules hold for its threads, save that a WebSocket's name lookup still
// in the resolver is left running, with the library pinned for it. Nothing of it runs until a track is
// opened.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
extern "C" __declspec(dllimport) void *__stdcall GetModuleHandleA(const char *name);
extern "C" __declspec(dllimport) void *__stdcall GetProcAddress(void *module, const char *name);
#else
#include <dlfcn.h>
#endif

#include "gdextension_interface.h"
#include "rs_core_capi.h"
#include "ct_ledger.h"
#include "host_shapes.h"

namespace {

// ------------------------------------------------------------------------------ interface

struct Gd {
  GDExtensionClassLibraryPtr library = nullptr;
  GDExtensionInterfaceGlobalGetSingleton global_get_singleton = nullptr;
  GDExtensionInterfaceClassdbGetMethodBind classdb_get_method_bind = nullptr;
  GDExtensionInterfaceObjectMethodBindPtrcall ptrcall = nullptr;
  GDExtensionInterfaceObjectDestroy object_destroy = nullptr;
  GDExtensionInterfaceObjectSetInstance object_set_instance = nullptr;
  GDExtensionInterfaceRefSetObject ref_set_object = nullptr;
  GDExtensionInterfaceClassdbConstructObject2 construct_object = nullptr;
  GDExtensionInterfaceClassdbRegisterExtensionClass5 register_class = nullptr;
  GDExtensionInterfaceClassdbRegisterExtensionClassMethod register_method = nullptr;
  GDExtensionInterfaceClassdbUnregisterExtensionClass unregister_class = nullptr;
  GDExtensionInterfaceStringNameNewWithLatin1Chars string_name_latin1 = nullptr;
  GDExtensionInterfaceStringNameNewWithUtf8CharsAndLen string_name_utf8 = nullptr;
  GDExtensionInterfaceStringNewWithUtf8CharsAndLen2 string_utf8 = nullptr;
  GDExtensionInterfaceStringToUtf8Chars string_to_utf8 = nullptr;
  GDExtensionInterfaceVariantCall variant_call = nullptr;
  GDExtensionInterfaceVariantNewNil variant_new_nil = nullptr;
  GDExtensionInterfaceVariantNewCopy variant_new_copy = nullptr;
  GDExtensionInterfaceVariantDestroy variant_destroy = nullptr;
  GDExtensionInterfacePrintError print_error = nullptr;
  GDExtensionInterfaceVariantGetType variant_get_type = nullptr;
  GDExtensionInterfaceGetVariantFromTypeConstructor get_from_type = nullptr;
  GDExtensionInterfaceGetVariantToTypeConstructor get_to_type = nullptr;
  GDExtensionInterfaceVariantGetPtrConstructor get_ptr_constructor = nullptr;
  GDExtensionInterfaceVariantGetPtrDestructor get_ptr_destructor = nullptr;
  GDExtensionInterfaceVariantGetPtrBuiltinMethod get_builtin_method = nullptr;
  GDExtensionInterfacePackedByteArrayOperatorIndex pba_index = nullptr;
  GDExtensionInterfacePackedByteArrayOperatorIndexConst pba_index_const = nullptr;
  GDExtensionInterfacePackedInt32ArrayOperatorIndex pi32_index = nullptr;
  GDExtensionInterfacePackedInt64ArrayOperatorIndex pi64_index = nullptr;
  GDExtensionInterfacePackedFloat32ArrayOperatorIndex pf32_index = nullptr;
  GDExtensionInterfacePackedFloat64ArrayOperatorIndex pf64_index = nullptr;
  GDExtensionInterfacePackedVector2ArrayOperatorIndex pv2_index = nullptr;
  GDExtensionInterfacePackedVector3ArrayOperatorIndex pv3_index = nullptr;
  GDExtensionInterfacePackedVector4ArrayOperatorIndex pv4_index = nullptr;
  GDExtensionInterfacePackedColorArrayOperatorIndex pcolor_index = nullptr;
  GDExtensionInterfaceDictionaryOperatorIndex dict_index = nullptr;

  GDExtensionVariantFromTypeConstructorFunc from[GDEXTENSION_VARIANT_TYPE_VARIANT_MAX] = {};
  GDExtensionTypeFromVariantConstructorFunc to[GDEXTENSION_VARIANT_TYPE_VARIANT_MAX] = {};
  GDExtensionPtrConstructor ctor[GDEXTENSION_VARIANT_TYPE_VARIANT_MAX] = {};
  GDExtensionPtrDestructor dtor[GDEXTENSION_VARIANT_TYPE_VARIANT_MAX] = {};
  GDExtensionPtrBuiltInMethod resize[GDEXTENSION_VARIANT_TYPE_VARIANT_MAX] = {};
  GDExtensionPtrBuiltInMethod pba_size = nullptr;
  GDExtensionPtrBuiltInMethod pi32_size = nullptr;
  GDExtensionPtrBuiltInMethod array_push_back = nullptr;
  GDExtensionPtrBuiltInMethod strings_push_back = nullptr;
};

Gd gd;
std::string g_missing;

template <typename T>
bool bind(GDExtensionInterfaceGetProcAddress get, const char *name, T *slot) {
  *slot = reinterpret_cast<T>(get(name));
  if (*slot == nullptr && g_missing.empty()) {
    g_missing = name;
  }
  return *slot != nullptr;
}

// Opaque engine values (sizes from extension_api.json, float_64).
struct alignas(8) Variant {
  uint8_t opaque[24];
};
struct alignas(8) Str {
  uint8_t opaque[8];
};
struct alignas(8) Packed {
  uint8_t opaque[16];
};

struct StringName {
  Str s{};
  bool valid = false;
  explicit StringName(const char *latin1) {
    gd.string_name_latin1(&s, latin1, false);
    valid = true;
  }
  StringName(const uint8_t *utf8, size_t len) {
    gd.string_name_utf8(&s, reinterpret_cast<const char *>(utf8), static_cast<GDExtensionInt>(len));
    valid = true;
  }
  ~StringName() {
    if (valid) gd.dtor[GDEXTENSION_VARIANT_TYPE_STRING_NAME](&s);
  }
  StringName(const StringName &) = delete;
  StringName &operator=(const StringName &) = delete;
  const void *ptr() const { return &s; }
};

struct String {
  Str s{};
  String(const uint8_t *utf8, size_t len) {
    gd.string_utf8(&s, reinterpret_cast<const char *>(utf8), static_cast<GDExtensionInt>(len));
  }
  explicit String(const std::string &t) : String(reinterpret_cast<const uint8_t *>(t.data()), t.size()) {}
  ~String() { gd.dtor[GDEXTENSION_VARIANT_TYPE_STRING](&s); }
  String(const String &) = delete;
  String &operator=(const String &) = delete;
};

// A packed array of `type`, owned.
struct PackedArray {
  Packed p{};
  GDExtensionVariantType type;
  explicit PackedArray(GDExtensionVariantType t) : type(t) { gd.ctor[t](&p, nullptr); }
  ~PackedArray() { gd.dtor[type](&p); }
  PackedArray(const PackedArray &) = delete;
  PackedArray &operator=(const PackedArray &) = delete;
  void resize(int64_t n) {
    int64_t ret = 0;
    const void *args[1] = {&n};
    gd.resize[type](&p, args, &ret, 1);
  }
  void *data() {
    switch (type) {
      case GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY:
        return gd.pba_index(&p, 0);
      case GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY:
        return gd.pi32_index(&p, 0);
      case GDEXTENSION_VARIANT_TYPE_PACKED_INT64_ARRAY:
        return gd.pi64_index(&p, 0);
      case GDEXTENSION_VARIANT_TYPE_PACKED_FLOAT32_ARRAY:
        return gd.pf32_index(&p, 0);
      case GDEXTENSION_VARIANT_TYPE_PACKED_FLOAT64_ARRAY:
        return gd.pf64_index(&p, 0);
      case GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR2_ARRAY:
        return gd.pv2_index(&p, 0);
      case GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR3_ARRAY:
        return gd.pv3_index(&p, 0);
      case GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR4_ARRAY:
        return gd.pv4_index(&p, 0);
      case GDEXTENSION_VARIANT_TYPE_PACKED_COLOR_ARRAY:
        return gd.pcolor_index(&p, 0);
      default:
        return nullptr;
    }
  }
  // Resizes to `bytes / element` elements and copies `bytes` in.
  void fill(const void *src, size_t bytes, size_t element) {
    resize(static_cast<int64_t>(bytes / element));
    if (bytes > 0) std::memcpy(data(), src, bytes);
  }
};

// ------------------------------------------------------------------------------ RenderingServer

enum Rs : int {
  RS_SET_DEFAULT_CLEAR_COLOR,
  RS_VIEWPORT_SET_CANVAS_TRANSFORM,
  RS_VIEWPORT_SET_CANVAS_CULL_MASK,
  RS_VIEWPORT_SET_SNAP_2D_TRANSFORMS,
  RS_VIEWPORT_SET_SNAP_2D_VERTICES,
  RS_FREE_RID,
  RS_TEXTURE_2D_PLACEHOLDER_CREATE,
  RS_TEXTURE_REPLACE,
  RS_CANVAS_TEXTURE_CREATE,
  RS_CANVAS_TEXTURE_SET_CHANNEL,
  RS_CANVAS_TEXTURE_SET_TEXTURE_FILTER,
  RS_CANVAS_TEXTURE_SET_TEXTURE_REPEAT,
  RS_CANVAS_TEXTURE_SET_SHADING_PARAMETERS,
  RS_TEXTURE_2D_CREATE,
  RS_TEXTURE_2D_UPDATE,
  RS_MESH_CREATE,
  RS_MESH_CLEAR,
  RS_MESH_ADD_SURFACE,
  RS_MESH_SET_CUSTOM_AABB,
  RS_MESH_SURFACE_UPDATE_VERTEX_REGION,
  RS_MESH_SURFACE_UPDATE_ATTRIBUTE_REGION,
  RS_MESH_SURFACE_UPDATE_SKIN_REGION,
  RS_MESH_SURFACE_UPDATE_INDEX_REGION,
  RS_SHADER_CREATE,
  RS_SHADER_SET_CODE,
  RS_SHADER_SET_DEFAULT_TEXTURE_PARAMETER,
  RS_MATERIAL_CREATE,
  RS_MATERIAL_SET_SHADER,
  RS_MATERIAL_SET_PARAM,
  RS_CANVAS_CREATE,
  RS_VIEWPORT_ATTACH_CANVAS,
  RS_VIEWPORT_REMOVE_CANVAS,
  RS_VIEWPORT_SET_CANVAS_STACKING,
  RS_CANVAS_SET_MODULATE,
  RS_VIEWPORT_SET_DEFAULT_CANVAS_ITEM_TEXTURE_FILTER,
  RS_VIEWPORT_SET_DEFAULT_CANVAS_ITEM_TEXTURE_REPEAT,
  RS_CANVAS_ITEM_CREATE,
  RS_CANVAS_ITEM_SET_PARENT,
  RS_CANVAS_ITEM_SET_TRANSFORM,
  RS_CANVAS_ITEM_SET_MODULATE,
  RS_CANVAS_ITEM_SET_SELF_MODULATE,
  RS_CANVAS_ITEM_SET_VISIBLE,
  RS_CANVAS_ITEM_SET_CLIP,
  RS_CANVAS_ITEM_SET_CUSTOM_RECT,
  RS_CANVAS_ITEM_SET_COPY_TO_BACKBUFFER,
  RS_CANVAS_ITEM_SET_CANVAS_GROUP_MODE,
  RS_CANVAS_ITEM_SET_VISIBILITY_LAYER,
  RS_CANVAS_ITEM_SET_Z_INDEX,
  RS_CANVAS_ITEM_SET_Z_AS_RELATIVE_TO_PARENT,
  RS_CANVAS_ITEM_SET_DRAW_BEHIND_PARENT,
  RS_CANVAS_ITEM_SET_DRAW_INDEX,
  RS_CANVAS_ITEM_SET_DEFAULT_TEXTURE_FILTER,
  RS_CANVAS_ITEM_SET_DEFAULT_TEXTURE_REPEAT,
  RS_CANVAS_ITEM_SET_MATERIAL,
  RS_CANVAS_ITEM_SET_USE_PARENT_MATERIAL,
  RS_CANVAS_ITEM_SET_INSTANCE_SHADER_PARAMETER,
  RS_CANVAS_ITEM_CLEAR,
  RS_CANVAS_ITEM_ADD_RECT,
  RS_CANVAS_ITEM_ADD_TEXTURE_RECT,
  RS_CANVAS_ITEM_ADD_TEXTURE_RECT_REGION,
  RS_CANVAS_ITEM_ADD_MSDF_TEXTURE_RECT_REGION,
  RS_CANVAS_ITEM_ADD_LINE,
  RS_CANVAS_ITEM_ADD_POLYLINE,
  RS_CANVAS_ITEM_ADD_MULTILINE,
  RS_CANVAS_ITEM_ADD_CIRCLE,
  RS_CANVAS_ITEM_ADD_PRIMITIVE,
  RS_CANVAS_ITEM_ADD_POLYGON,
  RS_CANVAS_ITEM_ADD_TRIANGLE_ARRAY,
  RS_CANVAS_ITEM_ADD_NINE_PATCH,
  RS_CANVAS_ITEM_ADD_SET_TRANSFORM,
  RS_CANVAS_ITEM_ADD_CLIP_IGNORE,
  RS_CANVAS_ITEM_ADD_MESH,
  // PM2: /11 multimesh.
  RS_MULTIMESH_CREATE,
  RS_MULTIMESH_ALLOCATE_DATA,
  RS_MULTIMESH_SET_MESH,
  RS_MULTIMESH_SET_CUSTOM_AABB,
  RS_MULTIMESH_SET_VISIBLE_INSTANCES,
  RS_MULTIMESH_SET_BUFFER,
  RS_CANVAS_ITEM_ADD_MULTIMESH,
  // PM6a: /12 GPU particles.
  RS_PARTICLES_CREATE,
  RS_PARTICLES_SET_EMITTING,
  RS_PARTICLES_SET_ONE_SHOT,
  RS_PARTICLES_SET_INTERPOLATE,
  RS_PARTICLES_SET_FRACTIONAL_DELTA,
  RS_PARTICLES_SET_USE_LOCAL_COORDINATES,
  RS_PARTICLES_SET_MODE,
  RS_PARTICLES_SET_AMOUNT,
  RS_PARTICLES_SET_FIXED_FPS,
  RS_PARTICLES_SET_DRAW_ORDER,
  RS_PARTICLES_SET_TRANSFORM_ALIGN,
  RS_PARTICLES_SET_AMOUNT_RATIO,
  RS_PARTICLES_SET_LIFETIME,
  RS_PARTICLES_SET_PRE_PROCESS_TIME,
  RS_PARTICLES_SET_EXPLOSIVENESS_RATIO,
  RS_PARTICLES_SET_RANDOMNESS_RATIO,
  RS_PARTICLES_SET_SPEED_SCALE,
  RS_PARTICLES_SET_COLLISION_BASE_SIZE,
  RS_PARTICLES_SET_INTERP_TO_END,
  RS_PARTICLES_REQUEST_PROCESS_TIME,
  RS_PARTICLES_SET_CUSTOM_AABB,
  RS_PARTICLES_SET_EMISSION_TRANSFORM,
  RS_PARTICLES_SET_EMITTER_VELOCITY,
  RS_PARTICLES_SET_TRAILS,
  RS_PARTICLES_SET_TRAIL_BIND_POSES,
  RS_PARTICLES_SET_PROCESS_MATERIAL,
  RS_PARTICLES_SET_SUBEMITTER,
  RS_PARTICLES_SET_DRAW_PASSES,
  RS_PARTICLES_SET_DRAW_PASS_MESH,
  RS_PARTICLES_RESTART,
  RS_PARTICLES_EMIT,
  RS_CANVAS_ITEM_ADD_PARTICLES,
  RS_TEXTURE_SET_SIZE_OVERRIDE,
  RS_GLOBAL_SHADER_PARAMETER_ADD,
  RS_GLOBAL_SHADER_PARAMETER_SET,
  RS_GLOBAL_SHADER_PARAMETER_REMOVE,
  RS_COUNT,
};

// Godot 4.5.1's method hashes (extension_api.json of the pinned 4.5.1 template).
struct RsBind {
  const char *name;
  int64_t hash;
};
constexpr RsBind RS_BINDS[RS_COUNT] = {
    {"set_default_clear_color", 2920490490},
    {"viewport_set_canvas_transform", 3608606053},
    {"viewport_set_canvas_cull_mask", 3411492887},
    {"viewport_set_snap_2d_transforms_to_pixel", 1265174801},
    {"viewport_set_snap_2d_vertices_to_pixel", 1265174801},
    {"free_rid", 2722037293},
    {"texture_2d_placeholder_create", 529393457},
    {"texture_replace", 395945892},
    {"canvas_texture_create", 529393457},
    {"canvas_texture_set_channel", 3822119138},
    {"canvas_texture_set_texture_filter", 1155129294},
    {"canvas_texture_set_texture_repeat", 1652956681},
    {"canvas_texture_set_shading_parameters", 2124967469},
    {"texture_2d_create", 2010018390},
    {"texture_2d_update", 999539803},
    {"mesh_create", 529393457},
    {"mesh_clear", 2722037293},
    {"mesh_add_surface", 1217542888},
    {"mesh_set_custom_aabb", 3696536120},
    {"mesh_surface_update_vertex_region", 2900195149},
    {"mesh_surface_update_attribute_region", 2900195149},
    {"mesh_surface_update_skin_region", 2900195149},
    {"mesh_surface_update_index_region", 2900195149},
    {"shader_create", 529393457},
    {"shader_set_code", 2726140452},
    {"shader_set_default_texture_parameter", 4094001817},
    {"material_create", 529393457},
    {"material_set_shader", 395945892},
    {"material_set_param", 3477296213},
    {"canvas_create", 529393457},
    {"viewport_attach_canvas", 395945892},
    {"viewport_remove_canvas", 395945892},
    {"viewport_set_canvas_stacking", 3713930247},
    {"canvas_set_modulate", 2948539648},
    {"viewport_set_default_canvas_item_texture_filter", 1155129294},
    {"viewport_set_default_canvas_item_texture_repeat", 1652956681},
    {"canvas_item_create", 529393457},
    {"canvas_item_set_parent", 395945892},
    {"canvas_item_set_transform", 1246044741},
    {"canvas_item_set_modulate", 2948539648},
    {"canvas_item_set_self_modulate", 2948539648},
    {"canvas_item_set_visible", 1265174801},
    {"canvas_item_set_clip", 1265174801},
    {"canvas_item_set_custom_rect", 1333997032},
    {"canvas_item_set_copy_to_backbuffer", 2429202503},
    {"canvas_item_set_canvas_group_mode", 3973586316},
    {"canvas_item_set_visibility_layer", 3411492887},
    {"canvas_item_set_z_index", 3411492887},
    {"canvas_item_set_z_as_relative_to_parent", 1265174801},
    {"canvas_item_set_draw_behind_parent", 1265174801},
    {"canvas_item_set_draw_index", 3411492887},
    {"canvas_item_set_default_texture_filter", 1155129294},
    {"canvas_item_set_default_texture_repeat", 1652956681},
    {"canvas_item_set_material", 395945892},
    {"canvas_item_set_use_parent_material", 1265174801},
    {"canvas_item_set_instance_shader_parameter", 3477296213},
    {"canvas_item_clear", 2722037293},
    {"canvas_item_add_rect", 3523446176},
    {"canvas_item_add_texture_rect", 324864032},
    {"canvas_item_add_texture_rect_region", 485157892},
    {"canvas_item_add_msdf_texture_rect_region", 97408773},
    {"canvas_item_add_line", 1819681853},
    {"canvas_item_add_polyline", 3098767073},
    {"canvas_item_add_multiline", 3098767073},
    {"canvas_item_add_circle", 333077949},
    {"canvas_item_add_primitive", 3731601077},
    {"canvas_item_add_polygon", 3580000528},
    {"canvas_item_add_triangle_array", 660261329},
    {"canvas_item_add_nine_patch", 389957886},
    {"canvas_item_add_set_transform", 1246044741},
    {"canvas_item_add_clip_ignore", 1265174801},
    {"canvas_item_add_mesh", 316450961},
    {"multimesh_create", 529393457},
    {"multimesh_allocate_data", 557240154},
    {"multimesh_set_mesh", 395945892},
    {"multimesh_set_custom_aabb", 3696536120},
    {"multimesh_set_visible_instances", 3411492887},
    {"multimesh_set_buffer", 2960552364},
    {"canvas_item_add_multimesh", 2131855138},
    {"particles_create", 529393457},
    {"particles_set_emitting", 1265174801},
    {"particles_set_one_shot", 1265174801},
    {"particles_set_interpolate", 1265174801},
    {"particles_set_fractional_delta", 1265174801},
    {"particles_set_use_local_coordinates", 1265174801},
    {"particles_set_mode", 3492270028},
    {"particles_set_amount", 3411492887},
    {"particles_set_fixed_fps", 3411492887},
    {"particles_set_draw_order", 935028487},
    {"particles_set_transform_align", 3264971368},
    {"particles_set_amount_ratio", 1794382983},
    {"particles_set_lifetime", 1794382983},
    {"particles_set_pre_process_time", 1794382983},
    {"particles_set_explosiveness_ratio", 1794382983},
    {"particles_set_randomness_ratio", 1794382983},
    {"particles_set_speed_scale", 1794382983},
    {"particles_set_collision_base_size", 1794382983},
    {"particles_set_interp_to_end", 1794382983},
    {"particles_request_process_time", 1794382983},
    {"particles_set_custom_aabb", 3696536120},
    {"particles_set_emission_transform", 3935195649},
    {"particles_set_emitter_velocity", 3227306858},
    {"particles_set_trails", 2010054925},
    {"particles_set_trail_bind_poses", 684822712},
    {"particles_set_process_material", 395945892},
    {"particles_set_subemitter", 395945892},
    {"particles_set_draw_passes", 3411492887},
    {"particles_set_draw_pass_mesh", 2310537182},
    {"particles_restart", 2722037293},
    {"particles_emit", 4043136117},
    {"canvas_item_add_particles", 2575754278},
    {"texture_set_size_override", 4288446313},
    {"global_shader_parameter_add", 463390080},
    {"global_shader_parameter_set", 3776071444},
    {"global_shader_parameter_remove", 3304788590},
};

// PM6a: the generic particles setters' binds, by `which`.
constexpr Rs PT_BOOL_BINDS[rsc::PT_BOOL_COUNT] = {
    RS_PARTICLES_SET_EMITTING, RS_PARTICLES_SET_ONE_SHOT, RS_PARTICLES_SET_INTERPOLATE,
    RS_PARTICLES_SET_FRACTIONAL_DELTA, RS_PARTICLES_SET_USE_LOCAL_COORDINATES,
};
constexpr Rs PT_INT_BINDS[rsc::PT_INT_COUNT] = {
    RS_PARTICLES_SET_MODE, RS_PARTICLES_SET_AMOUNT, RS_PARTICLES_SET_FIXED_FPS,
    RS_PARTICLES_SET_DRAW_ORDER, RS_PARTICLES_SET_TRANSFORM_ALIGN,
};
constexpr Rs PT_FLOAT_BINDS[rsc::PT_FLOAT_COUNT] = {
    RS_PARTICLES_SET_AMOUNT_RATIO,       RS_PARTICLES_SET_LIFETIME,
    RS_PARTICLES_SET_PRE_PROCESS_TIME,   RS_PARTICLES_SET_EXPLOSIVENESS_RATIO,
    RS_PARTICLES_SET_RANDOMNESS_RATIO,   RS_PARTICLES_SET_SPEED_SCALE,
    RS_PARTICLES_SET_COLLISION_BASE_SIZE, RS_PARTICLES_SET_INTERP_TO_END,
    RS_PARTICLES_REQUEST_PROCESS_TIME,
};
constexpr Rs PT_RID_BINDS[rsc::PT_RID_COUNT] = {RS_PARTICLES_SET_PROCESS_MATERIAL, RS_PARTICLES_SET_SUBEMITTER};

struct Engine {
  bool ready = false;
  std::string error;
  GDExtensionObjectPtr rs = nullptr;
  GDExtensionMethodBindPtr binds[RS_COUNT] = {};
  GDExtensionMethodBindPtr image_create_from_data = nullptr;
  GDExtensionMethodBindPtr refcounted_unreference = nullptr;
  // G8ku: Image.load_ktx_from_buffer (D14: Godot's own KTX2 loader picks the transcode target)
  // and the getters the transcode log reads.
  GDExtensionMethodBindPtr image_load_ktx = nullptr;
  GDExtensionMethodBindPtr image_get_format = nullptr;
  GDExtensionMethodBindPtr image_get_width = nullptr;
  GDExtensionMethodBindPtr image_get_height = nullptr;
  GDExtensionMethodBindPtr image_has_mipmaps = nullptr;
  GDExtensionMethodBindPtr image_get_data = nullptr;
  GDExtensionMethodBindPtr image_get_data_size = nullptr;
};
Engine engine;

bool engine_ready() {
  if (engine.ready) return true;
  if (!engine.error.empty()) return false;
  StringName rs_name("RenderingServer");
  engine.rs = gd.global_get_singleton(rs_name.ptr());
  if (engine.rs == nullptr) {
    engine.error = "RenderingServer singleton unavailable";
    return false;
  }
  for (int i = 0; i < RS_COUNT; i++) {
    StringName method(RS_BINDS[i].name);
    engine.binds[i] = gd.classdb_get_method_bind(rs_name.ptr(), method.ptr(), RS_BINDS[i].hash);
    if (engine.binds[i] == nullptr) {
      engine.error = std::string("RenderingServer.") + RS_BINDS[i].name + " has another hash";
      return false;
    }
  }
  StringName image("Image"), create("create_from_data"), refcounted("RefCounted"), unref("unreference");
  engine.image_create_from_data = gd.classdb_get_method_bind(image.ptr(), create.ptr(), 299398494);
  engine.refcounted_unreference = gd.classdb_get_method_bind(refcounted.ptr(), unref.ptr(), 2240911060);
  if (engine.image_create_from_data == nullptr || engine.refcounted_unreference == nullptr) {
    engine.error = "Image.create_from_data or RefCounted.unreference has another hash";
    return false;
  }
  {
    StringName ktx("load_ktx_from_buffer"), fmt("get_format"), w("get_width"), h("get_height"),
        mips("has_mipmaps"), data("get_data"), size("get_data_size");
    engine.image_load_ktx = gd.classdb_get_method_bind(image.ptr(), ktx.ptr(), 680677267);
    engine.image_get_format = gd.classdb_get_method_bind(image.ptr(), fmt.ptr(), 3847873762);
    engine.image_get_width = gd.classdb_get_method_bind(image.ptr(), w.ptr(), 3905245786);
    engine.image_get_height = gd.classdb_get_method_bind(image.ptr(), h.ptr(), 3905245786);
    engine.image_has_mipmaps = gd.classdb_get_method_bind(image.ptr(), mips.ptr(), 36873697);
    engine.image_get_data = gd.classdb_get_method_bind(image.ptr(), data.ptr(), 2362200018);
    engine.image_get_data_size = gd.classdb_get_method_bind(image.ptr(), size.ptr(), 3905245786);
    if (engine.image_load_ktx == nullptr || engine.image_get_format == nullptr ||
        engine.image_get_width == nullptr || engine.image_get_height == nullptr ||
        engine.image_has_mipmaps == nullptr || engine.image_get_data == nullptr ||
        engine.image_get_data_size == nullptr) {
      engine.error = "an Image method G8ku's KTX2 path calls has another hash";
      return false;
    }
  }
  engine.ready = true;
  return true;
}

HostShapes host_shapes;  // Set by load().

inline void rs_call(Rs which, std::initializer_list<const void *> args, void *ret = nullptr) {
  gd.ptrcall(engine.binds[which], engine.rs, args.size() ? args.begin() : nullptr, ret);
}

// Unbound RenderingServer setters must be located in this engine's vtable, not the
// capture binary's calibration: Object's prefix differs between engine builds. Ptrcall two
// bound setters on a stand-in object whose typed trampolines record the virtual slot. Only
// accept the header's exact distance and call the virtual immediately after the second setter.
// Keep each probe's virtual-call signature ABI-compatible (including RID by value on wasm).
struct RidByValue {
  uint64_t id;
};
namespace slotprobe {
constexpr int SLOTS = 640;
template <typename Rid, typename Value>
struct Probe {
  using Fn = void (*)(void *, Rid, Value);
  inline static int hit = -1;
  template <int N>
  static void tramp(void *, Rid, Value) {
    hit = N;
  }
  template <int... I>
  static constexpr std::array<Fn, sizeof...(I)> make_table(std::integer_sequence<int, I...>) {
    return {{&tramp<I>...}};
  }
  inline static const std::array<Fn, SLOTS> TABLE = make_table(std::make_integer_sequence<int, SLOTS>{});
  struct alignas(16) Fake {
    const Fn *vptr;
    uint8_t zero[8192];
  };

  static int adjacent_slot(Rs first, Rs second, int distance, const void *value, int (&hits)[2]) {
    static Fake fake;
    std::memset(&fake, 0, sizeof(fake));
    fake.vptr = TABLE.data();
    uint64_t rid = 0;
    const void *args[2] = {&rid, value};
    const Rs binds[2] = {first, second};
    for (int k = 0; k < 2; k++) {
      hit = -1;
      gd.ptrcall(engine.binds[binds[k]], &fake, args, nullptr);
      hits[k] = hit;
    }
    return hits[0] >= 0 && hits[1] == hits[0] + distance && hits[1] + 1 < SLOTS
               ? hits[1] + 1
               : -1;
  }
};
struct State {
  int slot = -2;  // -2: not probed; -1: refused for this engine.
  int unset = 0;
};
State identity, seed;
}  // namespace slotprobe

// RenderingServer does not bind canvas_item_set_use_identity_transform. In
// servers/rendering_server.h draw_behind_parent is six virtuals after clip, then identity
// immediately follows draw_behind_parent.
int identity_slot() {
  auto &state = slotprobe::identity;
  if (state.slot != -2) return state.slot;
  GDExtensionBool value = false;
  int hits[2] = {-1, -1};
  state.slot = slotprobe::Probe<RidByValue, bool>::adjacent_slot(
      RS_CANVAS_ITEM_SET_CLIP, RS_CANVAS_ITEM_SET_DRAW_BEHIND_PARENT, 6, &value, hits);
  if (state.slot < 0) {
    std::fprintf(stderr, "[rs_core_ext] canvas_item_set_use_identity_transform probe failed "
                         "(slots %d, %d): the item keeps its composed transform\n", hits[0], hits[1]);
  }
  return state.slot;
}

void set_use_identity_transform(uint64_t item, bool enable) {
  int slot = identity_slot();
  if (slot < 0) {
    slotprobe::identity.unset++;
    return;
  }
  void **vtable = *reinterpret_cast<void ***>(engine.rs);
  using Fn = void (*)(void *, RidByValue, bool);
  reinterpret_cast<Fn>(vtable[slot])(engine.rs, RidByValue{item}, enable);
}

// particles_set_seed is also unbound: collision_base_size follows amount_ratio by
// fourteen virtuals, then seed immediately follows collision_base_size.
int seed_slot() {
  auto &state = slotprobe::seed;
  if (state.slot != -2) return state.slot;
  double value = 0.0;
  int hits[2] = {-1, -1};
  state.slot = slotprobe::Probe<uint64_t, float>::adjacent_slot(
      RS_PARTICLES_SET_AMOUNT_RATIO, RS_PARTICLES_SET_COLLISION_BASE_SIZE, 14, &value, hits);
  if (state.slot < 0) {
    std::fprintf(stderr, "[rs_core_ext] particles_set_seed probe failed (slots %d, %d): seeds stay unset\n",
                 hits[0], hits[1]);
  }
  return state.slot;
}

void particles_set_seed(uint64_t particles, uint32_t seed) {
  int slot = seed_slot();
  if (slot < 0) {
    slotprobe::seed.unset++;
    return;
  }
  void **vtable = *reinterpret_cast<void ***>(engine.rs);
  using Fn = void (*)(void *, uint64_t, uint32_t);
  reinterpret_cast<Fn>(vtable[slot])(engine.rs, particles, seed);
}

// ------------------------------------------------------------------------------ the instance

struct Instance {
  RsCore *core = nullptr;
  std::unique_ptr<CtLedger> ct_ledger;
  std::unique_ptr<ShaderCodeLedger> shader_ledger;  // with ct_ledger
  uint64_t viewport = 0;
  uint64_t root_canvas = 0;
  // Only present for an opted-in receiver. It owns the draw callback and the
  // presentation RIDs. The core still owns the private canvas and its subtree.
  std::unique_ptr<Variant> background;
  uint64_t failed_bake = 0;
  std::vector<uint64_t> rids[6];
  // RIDs created/freed through the shim (diagnostics only).
  int64_t executed = 0;
  // G7o3: the last apply's split, in microseconds: the core's planner (rsc_apply), the op stream's
  // RenderingServer calls (execute) and the stats Variant tree (vt_variant).
  int64_t apply_plan_us = 0;
  int64_t apply_execute_us = 0;
  int64_t apply_stats_us = 0;
  // One JSON object per KTX2 the executor transcoded since the last take_transcodes();
  // `hash_uploads` (set_transcode_log) adds
  // the uploaded blocks' SHA-256, off by default (it hashes every transcoded texture).
  std::string transcodes;
  bool hash_uploads = false;
  int64_t transcode_failed = 0;
  // G8kf: KTX2 files transcoded ahead of the apply (`pretranscode`), by the SHA-256 of their bytes;
  // the executor takes its image from here instead of transcoding again. A failure is thus known
  // before any RenderingServer call, and the receiver falls back to `decoded` (Q3).
  std::map<std::string, GDExtensionObjectPtr> pretranscoded;
  // Texture uploads of the running op stream that Godot refused (rsc_uploads_failed's words), and
  // the variants refused for them since the last take_refused_uploads().
  std::vector<uint32_t> failed_uploads;
  // Textures made ahead of the apply (`upload`), by slot; 0 when Godot refused it or it was adopted.
  std::vector<uint64_t> early_textures;
  std::string refused_uploads;
  // W11d: the connection's live-coding decoder
  // (coding_open), and its last decoded message (valid until the next coding_decode).
  RscCoding *coding = nullptr;
  const uint8_t *coding_out = nullptr;
  size_t coding_out_len = 0;

  uint64_t &slot(uint32_t kind, uint32_t handle) {
    std::vector<uint64_t> &t = rids[kind];
    if (handle >= t.size()) t.resize(static_cast<size_t>(handle) + 1, 0);
    return t[handle];
  }
  void texture_slot(uint32_t handle, uint64_t rid, bool canvas = false) {
    auto &previous = slot(rsc::KIND_TEXTURE, handle);
    if (ct_ledger) ct_ledger->write(previous, rid, handle, canvas);
    previous = rid;
  }
  uint64_t rid(uint32_t word) {
    uint32_t kind = word >> 29;
    uint32_t handle = word & ((1u << 29) - 1);
    if (kind == rsc::KIND_NONE) return 0;
    if (kind == rsc::KIND_SPECIAL) return handle == 0 ? viewport : root_canvas;
    return slot(kind, handle);
  }
};

// ------------------------------------------------------------------------------ Variant trees

struct VtReader {
  const uint8_t *b;
  size_t n;
  size_t at = 0;
  Instance *inst;
  bool bad = false;

  bool need(size_t k) {
    if (at + k > n) {
      bad = true;
      return false;
    }
    return true;
  }
  uint8_t u8() { return need(1) ? b[at++] : 0; }
  uint32_t u32() {
    if (!need(4)) return 0;
    uint32_t v;
    std::memcpy(&v, b + at, 4);
    at += 4;
    return v;
  }
  int64_t i64() {
    if (!need(8)) return 0;
    int64_t v;
    std::memcpy(&v, b + at, 8);
    at += 8;
    return v;
  }
  double f64() {
    if (!need(8)) return 0;
    double v;
    std::memcpy(&v, b + at, 8);
    at += 8;
    return v;
  }
  // A length-prefixed UTF-8 run: (pointer, length).
  std::pair<const uint8_t *, size_t> raw() {
    uint32_t len = u32();
    if (!need(len)) return {b, 0};
    const uint8_t *p = b + at;
    at += len;
    return {p, len};
  }

  // Reads one value into `out` (uninitialized storage).
  void read(Variant *out) {
    uint8_t tag = u8();
    if (bad) {
      gd.variant_new_nil(out);
      return;
    }
    switch (tag) {
      case rsc::T_NIL:
        gd.variant_new_nil(out);
        return;
      case rsc::T_BOOL: {
        GDExtensionBool v = u8() != 0;
        gd.from[GDEXTENSION_VARIANT_TYPE_BOOL](out, &v);
        return;
      }
      case rsc::T_INT: {
        int64_t v = i64();
        gd.from[GDEXTENSION_VARIANT_TYPE_INT](out, &v);
        return;
      }
      case rsc::T_FLOAT: {
        double v = f64();
        gd.from[GDEXTENSION_VARIANT_TYPE_FLOAT](out, &v);
        return;
      }
      case rsc::T_STRING: {
        auto [p, len] = raw();
        String s(p, len);
        gd.from[GDEXTENSION_VARIANT_TYPE_STRING](out, &s.s);
        return;
      }
      case rsc::T_ARRAY: {
        uint32_t count = u32();
        Str arr{};
        gd.ctor[GDEXTENSION_VARIANT_TYPE_ARRAY](&arr, nullptr);
        for (uint32_t i = 0; i < count && !bad; i++) {
          Variant v;
          read(&v);
          const void *args[1] = {&v};
          gd.array_push_back(&arr, args, nullptr, 1);
          gd.variant_destroy(&v);
        }
        gd.from[GDEXTENSION_VARIANT_TYPE_ARRAY](out, &arr);
        gd.dtor[GDEXTENSION_VARIANT_TYPE_ARRAY](&arr);
        return;
      }
      case rsc::T_DICT: {
        uint32_t count = u32();
        Str dict{};
        gd.ctor[GDEXTENSION_VARIANT_TYPE_DICTIONARY](&dict, nullptr);
        for (uint32_t i = 0; i < count && !bad; i++) {
          auto [p, len] = raw();
          Variant key;
          {
            String k(p, len);
            gd.from[GDEXTENSION_VARIANT_TYPE_STRING](&key, &k.s);
          }
          Variant value;
          read(&value);
          GDExtensionVariantPtr slot = gd.dict_index(&dict, &key);
          gd.variant_destroy(slot);
          gd.variant_new_copy(slot, &value);
          gd.variant_destroy(&value);
          gd.variant_destroy(&key);
        }
        gd.from[GDEXTENSION_VARIANT_TYPE_DICTIONARY](out, &dict);
        gd.dtor[GDEXTENSION_VARIANT_TYPE_DICTIONARY](&dict);
        return;
      }
      case rsc::T_MATH: {
        auto type = static_cast<GDExtensionVariantType>(u8());
        uint8_t count = u8();
        bool ints = type == GDEXTENSION_VARIANT_TYPE_VECTOR2I || type == GDEXTENSION_VARIANT_TYPE_RECT2I ||
                    type == GDEXTENSION_VARIANT_TYPE_VECTOR3I || type == GDEXTENSION_VARIANT_TYPE_VECTOR4I;
        alignas(8) uint8_t buf[16 * 8] = {};
        for (uint8_t i = 0; i < count && i < 16; i++) {
          if (ints) {
            int32_t v = static_cast<int32_t>(i64());
            std::memcpy(buf + 4 * i, &v, 4);
          } else {
            float v = static_cast<float>(f64());
            std::memcpy(buf + 4 * i, &v, 4);
          }
        }
        if (bad || type >= GDEXTENSION_VARIANT_TYPE_VARIANT_MAX || gd.from[type] == nullptr) {
          bad = true;
          gd.variant_new_nil(out);
          return;
        }
        gd.from[type](out, buf);
        return;
      }
      case rsc::T_PACKED: {
        auto type = static_cast<GDExtensionVariantType>(u8());
        uint32_t count = u32();
        size_t comps = 1;
        bool ints = false, wide = false;
        switch (type) {
          case GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY:
            ints = true;
            break;
          case GDEXTENSION_VARIANT_TYPE_PACKED_INT64_ARRAY:
            ints = true;
            wide = true;
            break;
          case GDEXTENSION_VARIANT_TYPE_PACKED_FLOAT32_ARRAY:
            break;
          case GDEXTENSION_VARIANT_TYPE_PACKED_FLOAT64_ARRAY:
            wide = true;
            break;
          case GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR2_ARRAY:
            comps = 2;
            break;
          case GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR3_ARRAY:
            comps = 3;
            break;
          case GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR4_ARRAY:
          case GDEXTENSION_VARIANT_TYPE_PACKED_COLOR_ARRAY:
            comps = 4;
            break;
          default:
            bad = true;
            gd.variant_new_nil(out);
            return;
        }
        PackedArray arr(type);
        arr.resize(count);
        uint8_t *dst = static_cast<uint8_t *>(count ? arr.data() : nullptr);
        for (size_t i = 0; i < count * comps && !bad; i++) {
          if (ints && wide) {
            int64_t v = i64();
            std::memcpy(dst + 8 * i, &v, 8);
          } else if (ints) {
            int32_t v = static_cast<int32_t>(i64());
            std::memcpy(dst + 4 * i, &v, 4);
          } else if (wide) {
            double v = f64();
            std::memcpy(dst + 8 * i, &v, 8);
          } else {
            float v = static_cast<float>(f64());
            std::memcpy(dst + 4 * i, &v, 4);
          }
        }
        gd.from[type](out, &arr.p);
        return;
      }
      case rsc::T_RID: {
        uint64_t r = inst->rid(u32());
        gd.from[GDEXTENSION_VARIANT_TYPE_RID](out, &r);
        return;
      }
      case rsc::T_BYTES: {
        auto [p, len] = raw();
        PackedArray arr(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
        arr.fill(p, len, 1);
        gd.from[GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY](out, &arr.p);
        return;
      }
      case rsc::T_PACKED_STRINGS: {
        uint32_t count = u32();
        PackedArray arr(GDEXTENSION_VARIANT_TYPE_PACKED_STRING_ARRAY);
        for (uint32_t i = 0; i < count && !bad; i++) {
          auto [p, len] = raw();
          String s(p, len);
          const void *args[1] = {&s.s};
          GDExtensionBool ok = false;
          gd.strings_push_back(&arr.p, args, &ok, 1);
        }
        gd.from[GDEXTENSION_VARIANT_TYPE_PACKED_STRING_ARRAY](out, &arr.p);
        return;
      }
      default:
        bad = true;
        gd.variant_new_nil(out);
        return;
    }
  }
};

void vt_variant(Instance *inst, Variant *out) {
  size_t n = 0;
  const uint8_t *b = rsc_vt(inst->core, &n);
  VtReader r{b, n, 0, inst};
  r.read(out);
}

void text_string(Instance *inst, Variant *out) {
  size_t n = 0;
  const uint8_t *b = rsc_text(inst->core, &n);
  String s(b, n);
  gd.from[GDEXTENSION_VARIANT_TYPE_STRING](out, &s.s);
}

void text_bytes(Instance *inst, Variant *out) {
  size_t n = 0;
  const uint8_t *b = rsc_text(inst->core, &n);
  PackedArray arr(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
  arr.fill(b, n, 1);
  gd.from[GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY](out, &arr.p);
}

// ------------------------------------------------------------------------------ the op stream

struct OpReader {
  const uint32_t *w;
  size_t n;
  size_t at = 0;
  const uint8_t *arena;
  size_t arena_n;
  Instance *inst;

  uint32_t u() { return at < n ? w[at++] : 0; }
  int64_t i64() {
    uint64_t lo = u();
    uint64_t hi = u();
    return static_cast<int64_t>(lo | (hi << 32));
  }
  float f() {
    uint32_t bits = u();
    float v;
    std::memcpy(&v, &bits, 4);
    return v;
  }
  double fd() { return static_cast<double>(f()); }
  GDExtensionBool b() { return u() != 0; }
  uint64_t rid() { return inst->rid(u()); }
  void fs(float *out, int k) {
    for (int i = 0; i < k; i++) out[i] = f();
  }
  std::pair<const uint8_t *, size_t> bytes() {
    uint32_t off = u();
    uint32_t len = u();
    if (static_cast<size_t>(off) + len > arena_n) return {arena, 0};
    return {arena + off, len};
  }
  // A length-prefixed float array of `per`-float elements into a packed array.
  void farray(PackedArray &arr, int per) {
    uint32_t count = u();
    size_t floats = static_cast<size_t>(count) * per;
    arr.resize(count);
    if (count) {
      float *dst = static_cast<float *>(arr.data());
      for (size_t i = 0; i < floats; i++) dst[i] = f();
    }
  }
  void iarray(PackedArray &arr) {
    uint32_t count = u();
    arr.resize(count);
    if (count) {
      int32_t *dst = static_cast<int32_t *>(arr.data());
      for (size_t i = 0; i < count; i++) dst[i] = static_cast<int32_t>(u());
    }
  }
};

// Image.create_from_data(w, h, mipmaps, format, data) as an owned Object* (nullptr for a format
// the core did not code: -1, i.e. none of the six 8-bit formats and, from /8, the eight float
// formats RF RGF RGBF RGBAF RH RGH RGBH RGBAH, whose Image.Format values 8-15 the core sends as is.
// The engine's own GLES3 upload then applies its float rules: 32-bit
// floats become halves where OES_texture_float_linear is missing.)
GDExtensionObjectPtr make_image(OpReader &r, Instance *inst);

// a `uastc` variant's KTX2 file
// (rs-core verified its hash and checked its shape) through Image.load_ktx_from_buffer, which
// transcodes to the first target Godot's KTX2 loader finds in RenderingServer.has_os_feature
// (with 4 channels ASTC_4x4, BC7, BC3, ETC2_RGBA, then RGBA8). The transcode is logged.
GDExtensionObjectPtr transcode_ktx2(const uint8_t *p, size_t len, int64_t width, int64_t height,
                                    Instance *inst) {
  StringName image_class("Image");
  GDExtensionObjectPtr image = gd.construct_object(image_class.ptr());
  PackedArray data(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
  data.fill(p, len, 1);
  int64_t error = 0;
  const void *args[1] = {&data.p};
  const auto t0 = std::chrono::steady_clock::now();
  gd.ptrcall(engine.image_load_ktx, image, args, &error);
  const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now() - t0)
                         .count();
  char hash[65] = {0};
  rsc_sha256_hex(p, len, reinterpret_cast<uint8_t *>(hash));
  int64_t format = -1, w = 0, h = 0, data_size = 0;
  GDExtensionBool mips = false;
  if (error == 0) {
    gd.ptrcall(engine.image_get_format, image, nullptr, &format);
    gd.ptrcall(engine.image_get_width, image, nullptr, &w);
    gd.ptrcall(engine.image_get_height, image, nullptr, &h);
    gd.ptrcall(engine.image_has_mipmaps, image, nullptr, &mips);
    gd.ptrcall(engine.image_get_data_size, image, nullptr, &data_size);
  }
  std::string row = std::string("{\"hash\":\"") + hash + "\",\"ok\":" +
                    (error == 0 && (width < 0 || (w == width && h == height)) ? "true" : "false") +
                    ",\"error\":" + std::to_string(error) + ",\"format\":" + std::to_string(format) +
                    ",\"width\":" + std::to_string(w) + ",\"height\":" + std::to_string(h) +
                    ",\"mipmaps\":" + (mips ? "true" : "false") +
                    ",\"data_bytes\":" + std::to_string(data_size) +
                    ",\"ktx2_bytes\":" + std::to_string(len) + ",\"transcode_us\":" + std::to_string(us);
  if (error == 0 && inst->hash_uploads) {
    PackedArray out(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
    gd.ptrcall(engine.image_get_data, image, nullptr, &out.p);
    char digest[65] = {0};
    rsc_sha256_hex(data_size > 0 ? static_cast<const uint8_t *>(out.data()) : nullptr,
                   static_cast<size_t>(data_size), reinterpret_cast<uint8_t *>(digest));
    row += std::string(",\"data_sha256\":\"") + digest + "\"";
  }
  row += "}";
  inst->transcodes += (inst->transcodes.empty() ? "" : ",") + row;
  if (error != 0 || (width >= 0 && (w != width || h != height))) {
    ++inst->transcode_failed;
    GDExtensionBool last = false;
    gd.ptrcall(engine.refcounted_unreference, image, nullptr, &last);
    if (last) gd.object_destroy(image);
    return nullptr;
  }
  return image;
}


void release_image(GDExtensionObjectPtr image);

// The executor's KTX2 image: the pre-transcoded one when `pretranscode` already ran this file,
// else the transcode now. Dimensions are the entry's (the core checked the header against them).
GDExtensionObjectPtr make_ktx2_image(const uint8_t *p, size_t len, int64_t width, int64_t height,
                                     Instance *inst) {
  if (!inst->pretranscoded.empty()) {
    char hash[65] = {0};
    rsc_sha256_hex(p, len, reinterpret_cast<uint8_t *>(hash));
    auto it = inst->pretranscoded.find(hash);
    if (it != inst->pretranscoded.end()) {
      GDExtensionObjectPtr image = it->second;
      inst->pretranscoded.erase(it);
      int64_t w = 0, h = 0;
      gd.ptrcall(engine.image_get_width, image, nullptr, &w);
      gd.ptrcall(engine.image_get_height, image, nullptr, &h);
      if (w != width || h != height) {
        ++inst->transcode_failed;
        release_image(image);
        return nullptr;
      }
      return image;
    }
  }
  return transcode_ktx2(p, len, width, height, inst);
}

// G8kf: transcodes a KTX2 now and keeps the image for the executor. True when it transcoded (or
// already had); the row is logged either way.
bool pretranscode_ktx2(const uint8_t *p, size_t len, Instance *inst) {
  char hash[65] = {0};
  rsc_sha256_hex(p, len, reinterpret_cast<uint8_t *>(hash));
  if (inst->pretranscoded.count(hash) != 0) return true;
  GDExtensionObjectPtr image = transcode_ktx2(p, len, -1, -1, inst);
  if (image == nullptr) return false;
  inst->pretranscoded[hash] = image;
  return true;
}

void release_pretranscoded(Instance *inst) {
  for (auto &entry : inst->pretranscoded) release_image(entry.second);
  inst->pretranscoded.clear();
}

GDExtensionObjectPtr make_image(OpReader &r, Instance *inst) {
  int64_t format = static_cast<int32_t>(r.u());
  int64_t width = r.i64();
  int64_t height = r.i64();
  GDExtensionBool mipmaps = r.b();
  auto [p, len] = r.bytes();
  if (format == rsc::KTX2_FORMAT) return make_ktx2_image(p, len, width, height, inst);
  if (format < 0) return nullptr;
  PackedArray data(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
  data.fill(p, len, 1);
  GDExtensionObjectPtr image = nullptr;
  const void *args[5] = {&width, &height, &mipmaps, &format, &data.p};
  gd.ptrcall(engine.image_create_from_data, nullptr, args, &image);
  return image;
}

// Image.create_from_data answers an empty Image, not null, for data it refuses.
bool usable_image(GDExtensionObjectPtr image) {
  if (image == nullptr) return false;
  int64_t width = 0;
  gd.ptrcall(engine.image_get_width, image, nullptr, &width);
  return width > 0;
}

// A texture made from `image`, or 0 when Godot refuses it. Takes the image.
uint64_t create_texture(GDExtensionObjectPtr image) {
  uint64_t rid = 0;
  if (usable_image(image)) rs_call(RS_TEXTURE_2D_CREATE, {&image}, &rid);
  release_image(image);
  return rid;
}

void release_image(GDExtensionObjectPtr image) {
  if (image == nullptr) return;
  GDExtensionBool last = false;
  gd.ptrcall(engine.refcounted_unreference, image, nullptr, &last);
  if (last) gd.object_destroy(image);
}

// Frees the textures made ahead of an apply that did not use them.
void release_early_textures(Instance *inst) {
  for (uint64_t rid : inst->early_textures) {
    if (rid != 0) rs_call(RS_FREE_RID, {&rid});
  }
  inst->early_textures.clear();
}

void variant_from_bytes(Instance *inst, std::pair<const uint8_t *, size_t> b, Variant *out) {
  VtReader v{b.first, b.second, 0, inst};
  v.read(out);
}

// These calls must run in op order, in particular Release before FreeRid.
// Never re-enter the planner from a callback while its buffer is being read.
bool background_call(Instance *inst, const char *method, const GDExtensionConstVariantPtr *args = nullptr,
                     int count = 0) {
  StringName name(method);
  Variant result;
  GDExtensionCallError error{};
  gd.variant_call(inst->background.get(), name.ptr(), args, count, &result, &error);
  bool ok = error.error == GDEXTENSION_CALL_OK;
  if (!ok) {
    gd.print_error(method, __func__, __FILE__, __LINE__, false);
  } else if (count != 0) {
    // Bake must explicitly accept the request, including when script
    // execution stops before it can install the draw callback.
    GDExtensionBool success = 0;
    if (gd.variant_get_type(&result) == GDEXTENSION_VARIANT_TYPE_BOOL) {
      gd.to[GDEXTENSION_VARIANT_TYPE_BOOL](&success, &result);
    }
    ok = success != 0;
  }
  gd.variant_destroy(&result);
  return ok;
}

void background_bake(Instance *inst, OpReader &r) {
  uint64_t canvas = r.rid();
  int32_t size[] = {static_cast<int32_t>(r.u()), static_cast<int32_t>(r.u())};
  float stretch[6], xform[6], clear[4];
  r.fs(stretch, 6);
  r.fs(xform, 6);
  r.fs(clear, 4);
  int64_t mask = r.u();
  int64_t transforms = r.u(), vertices = r.u();
  int64_t filter = r.u(), repeat = r.u(), ticket = r.i64();
  Variant values[11];
  gd.from[GDEXTENSION_VARIANT_TYPE_RID](&values[0], &canvas);
  gd.from[GDEXTENSION_VARIANT_TYPE_VECTOR2I](&values[1], size);
  gd.from[GDEXTENSION_VARIANT_TYPE_TRANSFORM2D](&values[2], stretch);
  gd.from[GDEXTENSION_VARIANT_TYPE_TRANSFORM2D](&values[3], xform);
  gd.from[GDEXTENSION_VARIANT_TYPE_COLOR](&values[4], clear);
  gd.from[GDEXTENSION_VARIANT_TYPE_INT](&values[5], &mask);
  gd.from[GDEXTENSION_VARIANT_TYPE_INT](&values[6], &transforms);
  gd.from[GDEXTENSION_VARIANT_TYPE_INT](&values[7], &vertices);
  gd.from[GDEXTENSION_VARIANT_TYPE_INT](&values[8], &filter);
  gd.from[GDEXTENSION_VARIANT_TYPE_INT](&values[9], &repeat);
  gd.from[GDEXTENSION_VARIANT_TYPE_INT](&values[10], &ticket);
  GDExtensionConstVariantPtr args[11];
  for (int i = 0; i < 11; ++i) args[i] = &values[i];
  inst->failed_bake = background_call(inst, "bake", args, 11) ? 0 : ticket;
  for (auto &v : values) gd.variant_destroy(&v);
}

// Executes the core's current op stream. Returns the number of ops.
int64_t execute(Instance *inst) {
  size_t nw = 0, na = 0;
  const uint32_t *w = rsc_ops_words(inst->core, &nw);
  const uint8_t *arena = rsc_ops_arena(inst->core, &na);
  OpReader r{w, nw, 0, arena, na, inst};
  int64_t ops = 0;
  while (r.at < nw) {
    uint32_t op = r.u();
    ops++;
    switch (op) {
      case rsc::BackgroundBake:
        background_bake(inst, r);
        break;
      case rsc::BackgroundShow:
        background_call(inst, "show");
        break;
      case rsc::BackgroundCancel:
        background_call(inst, "cancel_pending");
        break;
      case rsc::BackgroundRelease:
        background_call(inst, "release");
        break;
      case rsc::SetDefaultClearColor: {
        float c[4];
        r.fs(c, 4);
        rs_call(RS_SET_DEFAULT_CLEAR_COLOR, {c});
        break;
      }
      case rsc::ViewportSetCanvasTransform: {
        uint64_t canvas = r.rid();
        float x[6];
        r.fs(x, 6);
        rs_call(RS_VIEWPORT_SET_CANVAS_TRANSFORM, {&inst->viewport, &canvas, x});
        break;
      }
      case rsc::ViewportSetCanvasCullMask: {
        int64_t mask = r.i64();
        rs_call(RS_VIEWPORT_SET_CANVAS_CULL_MASK, {&inst->viewport, &mask});
        break;
      }
      case rsc::ViewportSetSnap2d: {
        GDExtensionBool transforms = r.i64() != 0;
        GDExtensionBool vertices = r.i64() != 0;
        rs_call(RS_VIEWPORT_SET_SNAP_2D_TRANSFORMS, {&inst->viewport, &transforms});
        rs_call(RS_VIEWPORT_SET_SNAP_2D_VERTICES, {&inst->viewport, &vertices});
        break;
      }
      case rsc::FreeRid: {
        uint32_t word = r.u();
        uint64_t rid = inst->rid(word);
        rs_call(RS_FREE_RID, {&rid});
        if (inst->ct_ledger) inst->ct_ledger->free(rid);
        if (inst->shader_ledger) inst->shader_ledger->free(rid);
        uint32_t kind = word >> 29;
        if (kind < 6) inst->slot(kind, word & ((1u << 29) - 1)) = 0;
        break;
      }
      case rsc::Texture2dPlaceholderCreate: {
        uint32_t h = r.u();
        uint64_t rid = 0;
        rs_call(RS_TEXTURE_2D_PLACEHOLDER_CREATE, {}, &rid);
        inst->texture_slot(h, rid);
        break;
      }
      case rsc::TextureReplaceWithPlaceholder: {
        uint64_t tex = r.rid();
        uint64_t placeholder = 0;
        rs_call(RS_TEXTURE_2D_PLACEHOLDER_CREATE, {}, &placeholder);
        if (inst->ct_ledger) inst->ct_ledger->replace(tex);
        rs_call(RS_TEXTURE_REPLACE, {&tex, &placeholder});
        break;
      }
      case rsc::CanvasTextureCreate: {
        uint32_t h = r.u();
        uint64_t rid = 0;
        rs_call(RS_CANVAS_TEXTURE_CREATE, {}, &rid);
        inst->texture_slot(h, rid, true);
        break;
      }
      case rsc::CanvasTextureSetChannel: {
        uint64_t tex = r.rid();
        int64_t channel = r.u();
        uint64_t diffuse = r.rid();
        rs_call(RS_CANVAS_TEXTURE_SET_CHANNEL, {&tex, &channel, &diffuse});
        break;
      }
      case rsc::CanvasTextureSetFilter: {
        uint64_t tex = r.rid();
        int64_t v = r.u();
        rs_call(RS_CANVAS_TEXTURE_SET_TEXTURE_FILTER, {&tex, &v});
        break;
      }
      case rsc::CanvasTextureSetRepeat: {
        uint64_t tex = r.rid();
        int64_t v = r.u();
        rs_call(RS_CANVAS_TEXTURE_SET_TEXTURE_REPEAT, {&tex, &v});
        break;
      }
      case rsc::CanvasTextureSetShading: {
        uint64_t tex = r.rid();
        float values[4];
        r.fs(values, 4);
        // Godot replaces the colour's alpha with the shininess.
        float colour[4] = {values[0], values[1], values[2], 1.0f};
        double shininess = values[3];
        rs_call(RS_CANVAS_TEXTURE_SET_SHADING_PARAMETERS, {&tex, colour, &shininess});
        break;
      }
      case rsc::Texture2dCreate: {
        uint32_t h = r.u();
        uint64_t rid = create_texture(make_image(r, inst));
        if (rid == 0) inst->failed_uploads.push_back(h | 1u << 31);
        inst->texture_slot(h, rid);
        break;
      }
      case rsc::Texture2dUpload: {
        uint32_t slot = r.u();
        uint64_t rid = create_texture(make_image(r, inst));
        if (slot >= inst->early_textures.size()) inst->early_textures.resize(slot + 1, 0);
        inst->early_textures[slot] = rid;
        break;
      }
      case rsc::Texture2dAdopt: {
        uint32_t h = r.u();
        uint32_t slot = r.u();
        uint64_t rid = 0;
        if (slot < inst->early_textures.size()) std::swap(rid, inst->early_textures[slot]);
        if (rid == 0) inst->failed_uploads.push_back(h | 1u << 31);
        inst->texture_slot(h, rid);
        break;
      }
      case rsc::Texture2dUpdate: {
        uint32_t word = r.u();
        uint64_t tex = inst->rid(word);
        GDExtensionObjectPtr image = make_image(r, inst);
        int64_t layer = 0;
        if (usable_image(image)) {
          rs_call(RS_TEXTURE_2D_UPDATE, {&tex, &image, &layer});
        } else {
          inst->failed_uploads.push_back(word & ((1u << 29) - 1));
        }
        release_image(image);
        break;
      }
      case rsc::TextureReplaceWithImage: {
        uint32_t word = r.u();
        uint64_t tex = inst->rid(word);
        uint64_t replacement = create_texture(make_image(r, inst));
        if (replacement == 0) {
          // The texture keeps what it holds until a replacement succeeds.
          inst->failed_uploads.push_back(word & ((1u << 29) - 1));
          break;
        }
        if (inst->ct_ledger) inst->ct_ledger->replace(tex);
        rs_call(RS_TEXTURE_REPLACE, {&tex, &replacement});
        break;
      }
      case rsc::MeshCreate: {
        uint32_t h = r.u();
        uint64_t rid = 0;
        rs_call(RS_MESH_CREATE, {}, &rid);
        inst->slot(rsc::KIND_MESH, h) = rid;
        break;
      }
      case rsc::MeshClear: {
        uint64_t mesh = r.rid();
        rs_call(RS_MESH_CLEAR, {&mesh});
        break;
      }
      case rsc::MeshAddSurface: {
        uint64_t mesh = r.rid();
        int64_t primitive = r.u();
        int64_t format = r.i64();
        int64_t vertex_count = r.i64();
        int64_t index_count = r.i64();
        float aabb[6], uv[4];
        r.fs(aabb, 6);
        r.fs(uv, 4);
        std::pair<const uint8_t *, size_t> bufs[4];
        for (auto &b : bufs) b = r.bytes();
        Str dict{};
        gd.ctor[GDEXTENSION_VARIANT_TYPE_DICTIONARY](&dict, nullptr);
        auto put = [&](const char *key, Variant *value) {
          Variant k;
          {
            String ks(reinterpret_cast<const uint8_t *>(key), std::strlen(key));
            gd.from[GDEXTENSION_VARIANT_TYPE_STRING](&k, &ks.s);
          }
          GDExtensionVariantPtr slot = gd.dict_index(&dict, &k);
          gd.variant_destroy(slot);
          gd.variant_new_copy(slot, value);
          gd.variant_destroy(value);
          gd.variant_destroy(&k);
        };
        auto put_int = [&](const char *key, int64_t v) {
          Variant x;
          gd.from[GDEXTENSION_VARIANT_TYPE_INT](&x, &v);
          put(key, &x);
        };
        auto put_bytes = [&](const char *key, std::pair<const uint8_t *, size_t> b) {
          PackedArray a(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
          a.fill(b.first, b.second, 1);
          Variant x;
          gd.from[GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY](&x, &a.p);
          put(key, &x);
        };
        put_int("primitive", primitive);
        put_int("format", format);
        put_bytes("vertex_data", bufs[0]);
        put_bytes("attribute_data", bufs[1]);
        put_bytes("skin_data", bufs[2]);
        put_int("vertex_count", vertex_count);
        {
          Variant x;
          gd.from[GDEXTENSION_VARIANT_TYPE_AABB](&x, aabb);
          put("aabb", &x);
        }
        {
          Variant x;
          gd.from[GDEXTENSION_VARIANT_TYPE_VECTOR4](&x, uv);
          put("uv_scale", &x);
        }
        if (index_count > 0) {
          put_bytes("index_data", bufs[3]);
          put_int("index_count", index_count);
        }
        rs_call(RS_MESH_ADD_SURFACE, {&mesh, &dict});
        gd.dtor[GDEXTENSION_VARIANT_TYPE_DICTIONARY](&dict);
        break;
      }
      case rsc::MeshSetCustomAabb: {
        uint64_t mesh = r.rid();
        float aabb[6];
        r.fs(aabb, 6);
        rs_call(RS_MESH_SET_CUSTOM_AABB, {&mesh, aabb});
        break;
      }
      case rsc::MeshSurfaceUpdateRegion: {
        uint64_t mesh = r.rid();
        uint32_t which = r.u();
        int64_t surface = r.u();
        auto b = r.bytes();
        PackedArray data(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
        data.fill(b.first, b.second, 1);
        int64_t offset = 0;
        Rs fn = which == 0   ? RS_MESH_SURFACE_UPDATE_VERTEX_REGION
                : which == 1 ? RS_MESH_SURFACE_UPDATE_ATTRIBUTE_REGION
                : which == 2 ? RS_MESH_SURFACE_UPDATE_SKIN_REGION
                             : RS_MESH_SURFACE_UPDATE_INDEX_REGION;
        rs_call(fn, {&mesh, &surface, &offset, &data.p});
        break;
      }
      case rsc::ShaderCreate: {
        uint32_t h = r.u();
        uint64_t rid = 0;
        rs_call(RS_SHADER_CREATE, {}, &rid);
        inst->slot(rsc::KIND_SHADER, h) = rid;
        break;
      }
      case rsc::ShaderSetCode: {
        uint64_t shader = r.rid();
        auto b = r.bytes();
        String code(b.first, b.second);
        rs_call(RS_SHADER_SET_CODE, {&shader, &code.s});
        if (inst->shader_ledger) inst->shader_ledger->set(shader, {reinterpret_cast<const char *>(b.first), b.second});
        break;
      }
      case rsc::ShaderSetDefaultTexture: {
        uint64_t shader = r.rid();
        auto name = r.bytes();
        uint64_t tex = r.rid();
        int64_t index = r.i64();
        StringName sn(name.first, name.second);
        rs_call(RS_SHADER_SET_DEFAULT_TEXTURE_PARAMETER, {&shader, sn.ptr(), &tex, &index});
        break;
      }
      case rsc::MaterialCreate: {
        uint32_t h = r.u();
        uint64_t rid = 0;
        rs_call(RS_MATERIAL_CREATE, {}, &rid);
        inst->slot(rsc::KIND_MATERIAL, h) = rid;
        break;
      }
      case rsc::MaterialSetShader: {
        uint64_t material = r.rid();
        uint64_t shader = r.rid();
        rs_call(RS_MATERIAL_SET_SHADER, {&material, &shader});
        break;
      }
      case rsc::MaterialSetParam:
      case rsc::ItemSetInstanceParam: {
        uint64_t target = r.rid();
        auto name = r.bytes();
        auto value = r.bytes();
        StringName sn(name.first, name.second);
        Variant v;
        variant_from_bytes(inst, value, &v);
        rs_call(op == rsc::MaterialSetParam ? RS_MATERIAL_SET_PARAM : RS_CANVAS_ITEM_SET_INSTANCE_SHADER_PARAMETER,
                {&target, sn.ptr(), &v});
        gd.variant_destroy(&v);
        break;
      }
      case rsc::GlobalShaderAdd: {
        auto name = r.bytes();
        int64_t type = r.u();
        auto value = r.bytes();
        StringName sn(name.first, name.second);
        Variant v;
        variant_from_bytes(inst, value, &v);
        if (inst->shader_ledger) {
          inst->shader_ledger->global_added({reinterpret_cast<const char *>(name.first), name.second});
        }
        rs_call(RS_GLOBAL_SHADER_PARAMETER_ADD, {sn.ptr(), &type, &v});
        gd.variant_destroy(&v);
        break;
      }
      case rsc::GlobalShaderSet: {
        auto name = r.bytes();
        auto value = r.bytes();
        StringName sn(name.first, name.second);
        Variant v;
        variant_from_bytes(inst, value, &v);
        rs_call(RS_GLOBAL_SHADER_PARAMETER_SET, {sn.ptr(), &v});
        gd.variant_destroy(&v);
        break;
      }
      case rsc::GlobalShaderRemove: {
        auto name = r.bytes();
        StringName sn(name.first, name.second);
        if (inst->shader_ledger) {
          inst->shader_ledger->global_removed({reinterpret_cast<const char *>(name.first), name.second});
        }
        rs_call(RS_GLOBAL_SHADER_PARAMETER_REMOVE, {sn.ptr()});
        break;
      }
      case rsc::CanvasCreate: {
        uint32_t h = r.u();
        uint64_t rid = 0;
        rs_call(RS_CANVAS_CREATE, {}, &rid);
        inst->slot(rsc::KIND_CANVAS, h) = rid;
        break;
      }
      case rsc::ViewportAttachCanvas: {
        uint64_t canvas = r.rid();
        rs_call(RS_VIEWPORT_ATTACH_CANVAS, {&inst->viewport, &canvas});
        break;
      }
      case rsc::ViewportRemoveCanvas: {
        uint64_t canvas = r.rid();
        rs_call(RS_VIEWPORT_REMOVE_CANVAS, {&inst->viewport, &canvas});
        break;
      }
      case rsc::ViewportSetCanvasStacking: {
        uint64_t canvas = r.rid();
        int64_t layer = r.i64();
        int64_t sublayer = r.i64();
        rs_call(RS_VIEWPORT_SET_CANVAS_STACKING, {&inst->viewport, &canvas, &layer, &sublayer});
        break;
      }
      case rsc::CanvasSetModulate: {
        uint64_t canvas = r.rid();
        float c[4];
        r.fs(c, 4);
        rs_call(RS_CANVAS_SET_MODULATE, {&canvas, c});
        break;
      }
      case rsc::ViewportSetDefaultFilter: {
        int64_t v = r.u();
        rs_call(RS_VIEWPORT_SET_DEFAULT_CANVAS_ITEM_TEXTURE_FILTER, {&inst->viewport, &v});
        break;
      }
      case rsc::ViewportSetDefaultRepeat: {
        int64_t v = r.u();
        rs_call(RS_VIEWPORT_SET_DEFAULT_CANVAS_ITEM_TEXTURE_REPEAT, {&inst->viewport, &v});
        break;
      }
      case rsc::CanvasItemCreate: {
        uint32_t h = r.u();
        uint64_t rid = 0;
        rs_call(RS_CANVAS_ITEM_CREATE, {}, &rid);
        inst->slot(rsc::KIND_ITEM, h) = rid;
        break;
      }
      case rsc::ItemSetParent: {
        uint64_t item = r.rid();
        uint64_t parent = r.rid();
        rs_call(RS_CANVAS_ITEM_SET_PARENT, {&item, &parent});
        break;
      }
      case rsc::ItemSetTransform:
      case rsc::AddSetTransform: {
        uint64_t item = r.rid();
        float x[6];
        r.fs(x, 6);
        rs_call(op == rsc::ItemSetTransform ? RS_CANVAS_ITEM_SET_TRANSFORM : RS_CANVAS_ITEM_ADD_SET_TRANSFORM,
                {&item, x});
        break;
      }
      case rsc::ItemSetModulate:
      case rsc::ItemSetSelfModulate: {
        uint64_t item = r.rid();
        float c[4];
        r.fs(c, 4);
        rs_call(op == rsc::ItemSetModulate ? RS_CANVAS_ITEM_SET_MODULATE : RS_CANVAS_ITEM_SET_SELF_MODULATE,
                {&item, c});
        break;
      }
      case rsc::ItemSetVisible:
      case rsc::ItemSetClip:
      case rsc::ItemSetZRelative:
      case rsc::ItemSetDrawBehindParent:
      case rsc::ItemSetUseParentMaterial:
      case rsc::AddClipIgnore: {
        uint64_t item = r.rid();
        GDExtensionBool v = r.b();
        Rs fn = op == rsc::ItemSetVisible            ? RS_CANVAS_ITEM_SET_VISIBLE
                : op == rsc::ItemSetClip             ? RS_CANVAS_ITEM_SET_CLIP
                : op == rsc::ItemSetZRelative        ? RS_CANVAS_ITEM_SET_Z_AS_RELATIVE_TO_PARENT
                : op == rsc::ItemSetDrawBehindParent ? RS_CANVAS_ITEM_SET_DRAW_BEHIND_PARENT
                : op == rsc::ItemSetUseParentMaterial ? RS_CANVAS_ITEM_SET_USE_PARENT_MATERIAL
                                                      : RS_CANVAS_ITEM_ADD_CLIP_IGNORE;
        rs_call(fn, {&item, &v});
        break;
      }
      case rsc::ItemSetCustomRect: {
        uint64_t item = r.rid();
        GDExtensionBool use = r.b();
        float rect[4];
        r.fs(rect, 4);
        rs_call(RS_CANVAS_ITEM_SET_CUSTOM_RECT, {&item, &use, rect});
        break;
      }
      case rsc::ItemSetCopyToBackbuffer: {
        uint64_t item = r.rid();
        GDExtensionBool enabled = r.b();
        float rect[4];
        r.fs(rect, 4);
        rs_call(RS_CANVAS_ITEM_SET_COPY_TO_BACKBUFFER, {&item, &enabled, rect});
        break;
      }
      case rsc::ItemSetCanvasGroupMode: {
        // CG1: CanvasGroupMode is an enum (int64 in a ptrcall),
        // the two margins are `float` arguments (double in a ptrcall).
        uint64_t item = r.rid();
        int64_t mode = r.i64();
        double clear_margin = r.fd();
        GDExtensionBool fit_empty = r.b();
        double fit_margin = r.fd();
        GDExtensionBool blur_mipmaps = r.b();
        rs_call(RS_CANVAS_ITEM_SET_CANVAS_GROUP_MODE, {&item, &mode, &clear_margin, &fit_empty, &fit_margin, &blur_mipmaps});
        break;
      }
      case rsc::ItemSetVisibilityLayer:
      case rsc::ItemSetZIndex:
      case rsc::ItemSetDrawIndex: {
        uint64_t item = r.rid();
        int64_t v = r.i64();
        Rs fn = op == rsc::ItemSetVisibilityLayer ? RS_CANVAS_ITEM_SET_VISIBILITY_LAYER
                : op == rsc::ItemSetZIndex        ? RS_CANVAS_ITEM_SET_Z_INDEX
                                                  : RS_CANVAS_ITEM_SET_DRAW_INDEX;
        rs_call(fn, {&item, &v});
        break;
      }
      case rsc::ItemSetDefaultFilter:
      case rsc::ItemSetDefaultRepeat: {
        uint64_t item = r.rid();
        int64_t v = r.u();
        rs_call(op == rsc::ItemSetDefaultFilter ? RS_CANVAS_ITEM_SET_DEFAULT_TEXTURE_FILTER
                                                : RS_CANVAS_ITEM_SET_DEFAULT_TEXTURE_REPEAT,
                {&item, &v});
        break;
      }
      case rsc::ItemSetMaterial: {
        uint64_t item = r.rid();
        uint64_t material = r.rid();
        rs_call(RS_CANVAS_ITEM_SET_MATERIAL, {&item, &material});
        break;
      }
      case rsc::ItemClear: {
        uint64_t item = r.rid();
        rs_call(RS_CANVAS_ITEM_CLEAR, {&item});
        break;
      }
      case rsc::AddRect: {
        uint64_t item = r.rid();
        float rect[4], c[4];
        r.fs(rect, 4);
        r.fs(c, 4);
        GDExtensionBool aa = r.b();
        if (aa) host_shapes.rect(rect);
        rs_call(RS_CANVAS_ITEM_ADD_RECT, {&item, rect, c, &aa});
        break;
      }
      case rsc::AddTextureRect: {
        uint64_t item = r.rid();
        float rect[4], c[4];
        r.fs(rect, 4);
        uint64_t tex = r.rid();
        GDExtensionBool tile = r.b();
        r.fs(c, 4);
        GDExtensionBool transpose = r.b();
        rs_call(RS_CANVAS_ITEM_ADD_TEXTURE_RECT, {&item, rect, &tex, &tile, c, &transpose});
        break;
      }
      case rsc::AddTextureRectRegion: {
        uint64_t item = r.rid();
        float rect[4], src[4], c[4];
        r.fs(rect, 4);
        uint64_t tex = r.rid();
        r.fs(src, 4);
        r.fs(c, 4);
        GDExtensionBool transpose = r.b();
        GDExtensionBool clip_uv = r.b();
        rs_call(RS_CANVAS_ITEM_ADD_TEXTURE_RECT_REGION, {&item, rect, &tex, src, c, &transpose, &clip_uv});
        break;
      }
      case rsc::AddMsdfTextureRectRegion: {
        uint64_t item = r.rid();
        float rect[4], src[4], c[4];
        r.fs(rect, 4);
        uint64_t tex = r.rid();
        r.fs(src, 4);
        r.fs(c, 4);
        int64_t outline = r.i64();
        double px_range = r.fd();
        double scale = r.fd();
        rs_call(RS_CANVAS_ITEM_ADD_MSDF_TEXTURE_RECT_REGION,
                {&item, rect, &tex, src, c, &outline, &px_range, &scale});
        break;
      }
      case rsc::AddLine: {
        uint64_t item = r.rid();
        float from[2], to[2], c[4];
        r.fs(from, 2);
        r.fs(to, 2);
        r.fs(c, 4);
        double width = r.fd();
        GDExtensionBool aa = r.b();
        if (aa) width = host_shapes.line_width(width);
        rs_call(RS_CANVAS_ITEM_ADD_LINE, {&item, from, to, c, &width, &aa});
        break;
      }
      case rsc::AddPolyline:
      case rsc::AddMultiline: {
        uint64_t item = r.rid();
        PackedArray points(GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR2_ARRAY);
        PackedArray colors(GDEXTENSION_VARIANT_TYPE_PACKED_COLOR_ARRAY);
        r.farray(points, 2);
        r.farray(colors, 4);
        double width = r.fd();
        GDExtensionBool aa = r.b();
        if (aa) width = host_shapes.line_width(width);
        rs_call(op == rsc::AddPolyline ? RS_CANVAS_ITEM_ADD_POLYLINE : RS_CANVAS_ITEM_ADD_MULTILINE,
                {&item, &points.p, &colors.p, &width, &aa});
        break;
      }
      case rsc::AddCircle: {
        uint64_t item = r.rid();
        float pos[2], c[4];
        r.fs(pos, 2);
        double radius = r.fd();
        r.fs(c, 4);
        GDExtensionBool aa = r.b();
        if (aa) radius = host_shapes.circle_radius(radius, &aa);
        rs_call(RS_CANVAS_ITEM_ADD_CIRCLE, {&item, pos, &radius, c, &aa});
        break;
      }
      case rsc::AddPrimitive:
      case rsc::AddPolygon: {
        uint64_t item = r.rid();
        PackedArray points(GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR2_ARRAY);
        PackedArray colors(GDEXTENSION_VARIANT_TYPE_PACKED_COLOR_ARRAY);
        PackedArray uvs(GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR2_ARRAY);
        r.farray(points, 2);
        r.farray(colors, 4);
        r.farray(uvs, 2);
        uint64_t tex = r.rid();
        rs_call(op == rsc::AddPrimitive ? RS_CANVAS_ITEM_ADD_PRIMITIVE : RS_CANVAS_ITEM_ADD_POLYGON,
                {&item, &points.p, &colors.p, &uvs.p, &tex});
        break;
      }
      case rsc::AddTriangleArray: {
        uint64_t item = r.rid();
        PackedArray indices(GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY);
        PackedArray points(GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR2_ARRAY);
        PackedArray colors(GDEXTENSION_VARIANT_TYPE_PACKED_COLOR_ARRAY);
        PackedArray uvs(GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR2_ARRAY);
        PackedArray bones(GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY);
        PackedArray weights(GDEXTENSION_VARIANT_TYPE_PACKED_FLOAT32_ARRAY);
        r.iarray(indices);
        r.farray(points, 2);
        r.farray(colors, 4);
        r.farray(uvs, 2);
        uint64_t tex = r.rid();
        int64_t count = r.i64();
        rs_call(RS_CANVAS_ITEM_ADD_TRIANGLE_ARRAY,
                {&item, &indices.p, &points.p, &colors.p, &uvs.p, &bones.p, &weights.p, &tex, &count});
        break;
      }
      case rsc::AddNinePatch: {
        uint64_t item = r.rid();
        float rect[4], source[4], margins[4], c[4];
        r.fs(rect, 4);
        r.fs(source, 4);
        uint64_t tex = r.rid();
        r.fs(margins, 4);
        int64_t x_axis = r.u();
        int64_t y_axis = r.u();
        GDExtensionBool draw_center = r.b();
        r.fs(c, 4);
        rs_call(RS_CANVAS_ITEM_ADD_NINE_PATCH,
                {&item, rect, source, &tex, margins, margins + 2, &x_axis, &y_axis, &draw_center, c});
        break;
      }
      case rsc::AddMesh: {
        uint64_t item = r.rid();
        uint64_t mesh = r.rid();
        float x[6], c[4];
        r.fs(x, 6);
        r.fs(c, 4);
        uint64_t tex = r.rid();
        rs_call(RS_CANVAS_ITEM_ADD_MESH, {&item, &mesh, x, c, &tex});
        break;
      }
      // PM2: /11 multimesh; handles in the mesh table.
      case rsc::MultimeshCreate: {
        uint32_t h = r.u();
        uint64_t rid = 0;
        rs_call(RS_MULTIMESH_CREATE, {}, &rid);
        inst->slot(rsc::KIND_MESH, h) = rid;
        break;
      }
      case rsc::MultimeshAllocate: {
        uint64_t mm = r.rid();
        int64_t instances = r.i64();
        GDExtensionBool colors = r.b();
        GDExtensionBool custom = r.b();
        int64_t format = 0;  // MULTIMESH_TRANSFORM_2D
        GDExtensionBool indirect = 0;
        rs_call(RS_MULTIMESH_ALLOCATE_DATA, {&mm, &instances, &format, &colors, &custom, &indirect});
        break;
      }
      case rsc::MultimeshSetMesh: {
        uint64_t mm = r.rid();
        uint64_t mesh = r.rid();
        rs_call(RS_MULTIMESH_SET_MESH, {&mm, &mesh});
        break;
      }
      case rsc::MultimeshSetCustomAabb: {
        uint64_t mm = r.rid();
        float aabb[6];
        r.fs(aabb, 6);
        rs_call(RS_MULTIMESH_SET_CUSTOM_AABB, {&mm, aabb});
        break;
      }
      case rsc::MultimeshSetVisibleInstances: {
        uint64_t mm = r.rid();
        int64_t visible = r.i64();
        rs_call(RS_MULTIMESH_SET_VISIBLE_INSTANCES, {&mm, &visible});
        break;
      }
      case rsc::MultimeshSetBuffer: {
        uint64_t mm = r.rid();
        auto b = r.bytes();
        PackedArray data(GDEXTENSION_VARIANT_TYPE_PACKED_FLOAT32_ARRAY);
        data.fill(b.first, b.second, 4);
        rs_call(RS_MULTIMESH_SET_BUFFER, {&mm, &data.p});
        break;
      }
      case rsc::AddMultimesh: {
        uint64_t item = r.rid();
        uint64_t mm = r.rid();
        uint64_t tex = r.rid();
        rs_call(RS_CANVAS_ITEM_ADD_MULTIMESH, {&item, &mm, &tex});
        break;
      }
      case rsc::ItemSetUseIdentityTransform: {
        uint64_t item = r.rid();
        bool enable = r.b() != 0;
        set_use_identity_transform(item, enable);
        break;
      }
      // PM6a: /12 GPU particles; handles in the mesh table.
      case rsc::ParticlesCreate: {
        uint32_t h = r.u();
        uint64_t rid = 0;
        rs_call(RS_PARTICLES_CREATE, {}, &rid);
        inst->slot(rsc::KIND_MESH, h) = rid;
        break;
      }
      case rsc::ParticlesSetBool: {
        uint64_t p = r.rid();
        uint32_t which = r.u();
        GDExtensionBool v = r.b();
        if (which < rsc::PT_BOOL_COUNT) rs_call(PT_BOOL_BINDS[which], {&p, &v});
        break;
      }
      case rsc::ParticlesSetInt: {
        uint64_t p = r.rid();
        uint32_t which = r.u();
        int64_t v = r.i64();
        if (which < rsc::PT_INT_COUNT) rs_call(PT_INT_BINDS[which], {&p, &v});
        break;
      }
      case rsc::ParticlesSetFloat: {
        uint64_t p = r.rid();
        uint32_t which = r.u();
        double v = r.f();  // ptrcall passes float and double arguments as double
        if (which < rsc::PT_FLOAT_COUNT) rs_call(PT_FLOAT_BINDS[which], {&p, &v});
        break;
      }
      case rsc::ParticlesSetSeed: {
        uint64_t p = r.rid();
        int64_t seed = r.i64();
        particles_set_seed(p, static_cast<uint32_t>(seed));
        break;
      }
      case rsc::ParticlesSetCustomAabb: {
        uint64_t p = r.rid();
        float aabb[6];
        r.fs(aabb, 6);
        rs_call(RS_PARTICLES_SET_CUSTOM_AABB, {&p, aabb});
        break;
      }
      case rsc::ParticlesSetEmissionTransform: {
        uint64_t p = r.rid();
        float x[12];
        r.fs(x, 12);
        rs_call(RS_PARTICLES_SET_EMISSION_TRANSFORM, {&p, x});
        break;
      }
      case rsc::ParticlesSetEmitterVelocity: {
        uint64_t p = r.rid();
        float v[3];
        r.fs(v, 3);
        rs_call(RS_PARTICLES_SET_EMITTER_VELOCITY, {&p, v});
        break;
      }
      case rsc::ParticlesSetTrails: {
        uint64_t p = r.rid();
        GDExtensionBool on = r.b();
        double length = r.f();
        rs_call(RS_PARTICLES_SET_TRAILS, {&p, &on, &length});
        break;
      }
      case rsc::ParticlesSetTrailBindPoses: {
        uint64_t p = r.rid();
        uint32_t count = r.u();
        // An untyped Array of Transform3D: the bind's TypedArray<Transform3D> argument converts it.
        Str arr{};
        gd.ctor[GDEXTENSION_VARIANT_TYPE_ARRAY](&arr, nullptr);
        for (uint32_t k = 0; k < count; k++) {
          float x[12];
          r.fs(x, 12);
          Variant v;
          gd.from[GDEXTENSION_VARIANT_TYPE_TRANSFORM3D](&v, x);
          const void *args[1] = {&v};
          gd.array_push_back(&arr, args, nullptr, 1);
          gd.variant_destroy(&v);
        }
        rs_call(RS_PARTICLES_SET_TRAIL_BIND_POSES, {&p, &arr});
        gd.dtor[GDEXTENSION_VARIANT_TYPE_ARRAY](&arr);
        break;
      }
      case rsc::ParticlesSetRid: {
        uint64_t p = r.rid();
        uint32_t which = r.u();
        uint64_t other = r.rid();
        if (which < rsc::PT_RID_COUNT) rs_call(PT_RID_BINDS[which], {&p, &other});
        break;
      }
      case rsc::ParticlesSetDrawPasses: {
        uint64_t p = r.rid();
        int64_t n = r.i64();
        rs_call(RS_PARTICLES_SET_DRAW_PASSES, {&p, &n});
        break;
      }
      case rsc::ParticlesSetDrawPassMesh: {
        uint64_t p = r.rid();
        int64_t pass = r.i64();
        uint64_t mesh = r.rid();
        rs_call(RS_PARTICLES_SET_DRAW_PASS_MESH, {&p, &pass, &mesh});
        break;
      }
      case rsc::ParticlesRestart: {
        uint64_t p = r.rid();
        rs_call(RS_PARTICLES_RESTART, {&p});
        break;
      }
      case rsc::ParticlesEmit: {
        uint64_t p = r.rid();
        float x[12], vel[3], color[4], custom[4];
        r.fs(x, 12);
        r.fs(vel, 3);
        r.fs(color, 4);
        r.fs(custom, 4);
        int64_t flags = r.i64();
        rs_call(RS_PARTICLES_EMIT, {&p, x, vel, color, custom, &flags});
        break;
      }
      case rsc::AddParticles: {
        uint64_t item = r.rid();
        uint64_t p = r.rid();
        uint64_t tex = r.rid();
        rs_call(RS_CANVAS_ITEM_ADD_PARTICLES, {&item, &p, &tex});
        break;
      }
      case rsc::TextureSetSizeOverride: {
        uint64_t tex = r.rid();
        int64_t width = r.u();
        int64_t height = r.u();
        if (tex != 0) rs_call(RS_TEXTURE_SET_SIZE_OVERRIDE, {&tex, &width, &height});
        break;
      }
      default: {
        // An engine error, so that a replay or a self-test that drops operations fails.
        std::string text = "rs_core_ext: unknown op " + std::to_string(op) + " at word " +
                           std::to_string(r.at - 1) + "; the rest of this batch is dropped";
        gd.print_error(text.c_str(), "execute", __FILE__, __LINE__, 0);
        return ops;
      }
    }
  }
  if (inst->shader_ledger) {
    for (const std::string &gone : inst->shader_ledger->end_batch()) {
      std::string text = "rs_core_ext: global shader parameter " + gone + " is removed while a shader still names it";
      gd.print_error(text.c_str(), "execute", __FILE__, __LINE__, 0);
    }
  }
  inst->executed += ops;
  return ops;
}

// ------------------------------------------------------------------------------ arguments

bool arg_is(GDExtensionConstVariantPtr v, GDExtensionVariantType t) {
  return gd.variant_get_type(v) == t;
}

int64_t arg_int(GDExtensionConstVariantPtr v) {
  int64_t out = 0;
  gd.to[GDEXTENSION_VARIANT_TYPE_INT](&out, const_cast<GDExtensionVariantPtr>(v));
  return out;
}

double arg_float(GDExtensionConstVariantPtr v) {
  if (arg_is(v, GDEXTENSION_VARIANT_TYPE_INT)) return static_cast<double>(arg_int(v));
  double out = 0;
  gd.to[GDEXTENSION_VARIANT_TYPE_FLOAT](&out, const_cast<GDExtensionVariantPtr>(v));
  return out;
}

bool arg_bool(GDExtensionConstVariantPtr v) {
  GDExtensionBool out = 0;
  gd.to[GDEXTENSION_VARIANT_TYPE_BOOL](&out, const_cast<GDExtensionVariantPtr>(v));
  return out != 0;
}

uint64_t arg_rid(GDExtensionConstVariantPtr v) {
  uint64_t out = 0;
  gd.to[GDEXTENSION_VARIANT_TYPE_RID](&out, const_cast<GDExtensionVariantPtr>(v));
  return out;
}

std::string arg_string(GDExtensionConstVariantPtr v) {
  Str s{};
  gd.to[GDEXTENSION_VARIANT_TYPE_STRING](&s, const_cast<GDExtensionVariantPtr>(v));
  GDExtensionInt n = gd.string_to_utf8(&s, nullptr, 0);
  std::string out(static_cast<size_t>(n > 0 ? n : 0), '\0');
  if (n > 0) gd.string_to_utf8(&s, out.data(), n);
  gd.dtor[GDEXTENSION_VARIANT_TYPE_STRING](&s);
  return out;
}

// A PackedByteArray argument, held (COW, no copy) while `data`/`size` are in use.
struct BytesArg {
  Packed p{};
  const uint8_t *data = nullptr;
  size_t size = 0;
  explicit BytesArg(GDExtensionConstVariantPtr v) {
    gd.to[GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY](&p, const_cast<GDExtensionVariantPtr>(v));
    int64_t n = 0;
    gd.pba_size(&p, nullptr, &n, 0);
    size = static_cast<size_t>(n);
    if (size > 0) data = gd.pba_index_const(&p, 0);
  }
  ~BytesArg() { gd.dtor[GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY](&p); }
  BytesArg(const BytesArg &) = delete;
  BytesArg &operator=(const BytesArg &) = delete;
};

void ret_bool(GDExtensionVariantPtr r, bool b) {
  GDExtensionBool v = b;
  gd.from[GDEXTENSION_VARIANT_TYPE_BOOL](r, &v);
}
void ret_int(GDExtensionVariantPtr r, int64_t v) { gd.from[GDEXTENSION_VARIANT_TYPE_INT](r, &v); }

void ret_string(GDExtensionVariantPtr r, const std::string &s) {
  String str(s);
  gd.from[GDEXTENSION_VARIANT_TYPE_STRING](r, &str.s);
}

// PFB: RenderingServer.get_current_rendering_method() is
// "gl_compatibility". Read once.
bool rendering_is_gl_compatibility() {
  static int known = -1;
  if (known >= 0) return known == 1;
  known = 0;
  StringName rs_name("RenderingServer"), method("get_current_rendering_method");
  void *rs = gd.global_get_singleton(rs_name.ptr());
  GDExtensionMethodBindPtr bind =
      rs != nullptr ? gd.classdb_get_method_bind(rs_name.ptr(), method.ptr(), 201670096) : nullptr;
  if (bind != nullptr) {
    Str name{};
    gd.ptrcall(bind, rs, nullptr, &name);
    GDExtensionInt n = gd.string_to_utf8(&name, nullptr, 0);
    std::string text(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) gd.string_to_utf8(&name, text.data(), n);
    gd.dtor[GDEXTENSION_VARIANT_TYPE_STRING](&name);
    known = text == "gl_compatibility" ? 1 : 0;
  }
  return known == 1;
}

// GL_MAX_TEXTURE_SIZE of the context current on this thread, 0 when there is none. Godot tells
// scripts no texture limit under gl_compatibility, so this asks the GL library the engine loaded.
int64_t gl_max_texture_side() {
#ifdef _WIN32
#define RS_GL_CALL __stdcall
#else
#define RS_GL_CALL
#endif
  using GetIntegerv = void(RS_GL_CALL *)(unsigned int, int *);
#undef RS_GL_CALL
  constexpr unsigned int MAX_TEXTURE_SIZE = 0x0D33;
  auto ask = [](void *function) {
    int side = 0;
    if (function != nullptr) reinterpret_cast<GetIntegerv>(function)(MAX_TEXTURE_SIZE, &side);
    return side > 0 ? side : 0;
  };
#ifdef _WIN32
  void *gl = GetModuleHandleA("opengl32.dll");
  return gl != nullptr ? ask(GetProcAddress(gl, "glGetIntegerv")) : 0;
#else
  for (const char *name : {"libGLESv2.so", "libGL.so.1", "libOpenGL.so.0", "libGLESv2.so.2"}) {
    void *gl = dlopen(name, RTLD_LAZY | RTLD_NOLOAD);
    if (gl == nullptr) continue;
    int side = ask(dlsym(gl, "glGetIntegerv"));
    dlclose(gl);
    if (side > 0) return side;
  }
  // An EGL context can come without any of these loaded by name.
  for (const char *name : {"libEGL.so", "libEGL.so.1"}) {
    void *egl = dlopen(name, RTLD_LAZY | RTLD_NOLOAD);
    if (egl == nullptr) continue;
    using GetProc = void *(*)(const char *);
    auto get = reinterpret_cast<GetProc>(dlsym(egl, "eglGetProcAddress"));
    int side = ask(get != nullptr ? get("glGetIntegerv") : nullptr);
    dlclose(egl);
    if (side > 0) return side;
  }
  return 0;
#endif
}

// ------------------------------------------------------------------------------ methods

enum Method : int {
  M_OPEN,
  M_SESSION,
  M_BEGIN_SESSION,
  M_ACCEPT,
  M_RESOURCE_PAYLOAD,
  M_NEEDED,
  M_PROVIDE,
  M_PROVIDE_LIBRARY,
  M_APPLY,
  M_DISPOSE,
  M_STATE_JSON,
  M_COUNTERS,
  M_SET_FULL_SCAN,
  M_OP_COUNT,
  M_SET_DIGEST_DEFERRED,
  M_ENABLE_PARAMETERS_ONLY,
  M_SET_STATIC_SHADERS,
  M_SET_STATIC_PARTICLES,
  M_SET_STATIC_BACKGROUND,
  M_BACKGROUND_DRAWN,
  M_STATIC_BACKGROUND_STATS,
  M_SET_DIGEST_POLICY,
  M_SET_SUMMARY_UPLOADS,
  M_RECORD_DIGEST,
  M_STAGE,
  M_UNSTAGE,
  M_APPLY_TIMING,
  M_SET_DELIVERY,
  M_MAX_TEXTURE_SIDE,
  M_SET_MAX_TEXTURE_SIDE,
  M_SET_VARIANT_UPGRADE,
  M_SET_TRANSCODE_LOG,
  M_TAKE_TRANSCODES,
  M_PRETRANSCODE,
  M_REFUSE_VARIANT,
  M_CHECK_VARIANT,
  M_TAKE_REFUSED_UPLOADS,
  // W11d: the /11 receiver calls and W11t's live coding.
  M_TAKE_RELEASED,
  M_CHECK_FETCH,
  M_HINT_SELECT,
  M_TRANSPORT_SKIP,
  M_DYNAMIC_SHA256,
  M_CODING_OPEN,
  M_CODING_DECODE,
  M_CODING_OUTPUT,
  M_CODING_SEQ,
  M_CODING_ERROR,
  M_CODING_STATS,
  M_SET_HIT_FILTERS,
  M_HIT_TEST,
  M_TO_GAME,
  M_CLIENT_HELLO,
  M_RESOLVE_DESCRIPTOR,
  M_PARSE_HOST_ERROR,
  M_ENCODE_ACK,
  M_SUBPROTOCOL,
  M_MOVEMENT,
  M_INPUT_ECHO,
  M_ENABLE_RIGID3D,
  M_RIGID3D_SUBMITTED,
  M_RIGID3D_RESOURCE,
  M_ENABLE_RIGID3D_MISSING,
  M_RIGID3D_DRAWN,
  M_MARK_MISSING,
  M_NAMES,
  M_ENABLE_CANVAS2D,
  M_UPLOADABLE,
  M_UPLOAD,
  M_COUNT,
};

struct MethodSpec {
  const char *name;
  int args;
};
constexpr MethodSpec METHODS[M_COUNT] = {
    {"open", 4},             // (viewport: RID, root_canvas: RID, sabotage: String, hsr: String) -> String ("" ok)
    {"session", 3},          // (data: PackedByteArray, offset: int, version: int (24)) -> Dictionary
    {"begin_session", 0},    // () -> int (ops executed)
    {"accept", 2},           // (data: PackedByteArray, offset: int) -> Dictionary
    {"resource_payload", 0}, // () -> PackedByteArray
    {"needed", 0},           // () -> Dictionary
    {"provide", 2},          // (hash: String, data: PackedByteArray) -> String ("" ok)
    {"provide_library", 3},  // (hash: String, ok: bool, code_or_detail: String) -> void
    {"apply", 0},            // () -> Dictionary (stats) or String (error)
    {"dispose", 0},          // () -> int (RIDs freed)
    {"state_json", 0},       // () -> String
    {"counters", 0},         // () -> Dictionary
    {"set_full_scan", 1},    // (on: bool) -> void
    {"op_count", 0},         // () -> int (the core's opcode count, a constant: G7xw's probe call)
    {"set_digest_deferred", 1}, // (on: bool) -> void (G7o2: the next session defers record digests)
    {"enable_parameters_only", 0},
    {"set_static_shaders", 1}, // (on: bool) -> bool (pin material TIME)
    {"set_static_particles", 1}, // (on: bool) -> bool
    {"set_static_background", 2}, // (on: bool, executor: Object) -> bool
    {"background_drawn", 2}, // (ticket: int, success: bool) -> bool
    {"static_background_stats", 0}, // JSON or empty when absent
    {"set_digest_policy", 1}, // (policy: int) -> bool (0 inline, 1 deferred, 2 never)
    {"set_summary_uploads", 1}, // (on: bool) -> void (counts instead of evidence rows)
    {"record_digest", 2},    // (data: PackedByteArray, offset: int) -> String (sha256 hex, "" on error)
    {"stage", 2},            // (hash: String, data: PackedByteArray) -> String ("" ok; G7o3)
    {"unstage", 1},          // (hash: String) -> void (G7o3)
    {"apply_timing", 0},     // () -> int: the last apply's plan | execute << 21 | stats << 42, in us (G7o3)
    {"set_delivery", 2},     // (texture_encodings: String, gpu_formats: String) -> String ("" ok; G8kp)
    {"max_texture_side", 0}, // () -> int: gl_compatibility's largest texture side (0 unknown)
    {"set_max_texture_side", 1}, // (side: int) -> void: no compressed texture over it is chosen
    {"set_variant_upgrade", 1}, // (on: bool) -> void (G8ku: D6 upgrade instead of keep)
    {"set_transcode_log", 1}, // (hash_uploads: bool) -> void (G8ku: hash each transcoded upload)
    {"take_transcodes", 0},  // () -> String: a JSON array of the KTX2 transcodes since the last call
    {"pretranscode", 2},     // (hash: String, ktx2: PackedByteArray) -> bool (G8kf: transcode ahead of the apply)
    {"refuse_variant", 1},   // (hash: String) -> void (G8kf: D3 skips this variant; Q3 fallback)
    {"check_variant", 2},    // (hash: String, payload: PackedByteArray) -> bool (uploadable as its entry)
    {"take_refused_uploads", 0},  // () -> String: the variants Godot refused to upload since the last call
    // W11d
    {"take_released", 0},    // () -> Array[String]: hashes the /11 retention rule dropped since the last call
    {"check_fetch", 1},      // (hash: String) -> String ("" may fetch; else inline-fetch-zero: ...)
    {"hint_select", 1},      // (hash: String) -> String (selected payload JSON or empty)
    {"transport_skip", 0},   // () -> void: a coding resync skipped transactions; the next is full
    {"dynamic_sha256", 0},   // () -> String: GSW's dynamic_sha256 digest of the bodies held (evidence)
    {"coding_open", 2},      // (offer: String, max_bytes: int) -> void: a new connection's decoder
    {"coding_decode", 1},    // (message: PackedByteArray) -> int: 1 decoded, 2 uncoded, 0 skipped, -1 error
    {"coding_output", 0},    // () -> PackedByteArray: the last decoded message (after a 1)
    {"coding_seq", 0},       // () -> int: the last message's envelope seq (0: not a transaction)
    {"coding_error", 0},     // () -> String: the last -1's error
    {"coding_stats", 0},     // () -> String: the connection's coding stats (JSON)
    {"set_hit_filters", 2},  // (PackedInt32Array, PackedByteArray) -> String (empty on success)
    {"hit_test", 2},         // (x, y) -> int: GUI tree order only
    {"to_game", 2},          // (x, y) -> PackedFloat64Array (empty for a singular override)
    {"client_hello", 1}, // UTF-8 JSON/text -> String
    {"resolve_descriptor", 1}, // UTF-8 JSON/text -> String
    {"parse_host_error", 1}, // UTF-8 JSON/text -> String
    {"encode_ack", 1}, // UTF-8 JSON/text -> String
    {"subprotocol", 1}, // UTF-8 JSON/text -> String
    {"movement", 1}, // local presentation query or redraw
    {"input_echo", 1}, // UTF-8 JSON operation -> String (rs-core input_echo::call)
    {"enable_rigid3d", 0},
    {"rigid3d_submitted", 0},
    {"rigid3d_resource", 1},         // (hash: String) -> Dictionary, once per decoded resource
    {"enable_rigid3d_missing", 0},   // () -> bool: version 3, with pictures drawn without missing resources
    {"rigid3d_drawn", 0},            // () -> Dictionary: the world as drawn now, or String: the error
    {"mark_missing", 1},             // (hash: String) -> bool: needed() named it and it is not there
    {"names", 1},                    // (hash: String) -> bool: the newest accepted picture names it
    // (found cull mask: int, found snap transforms: bool, found snap vertices: bool,
    //  highest n of the project's own gsw_g<n>_ globals: int) -> void
    {"enable_canvas2d", 4},
    {"uploadable", 0},       // () -> String: of the last needed(), what `upload` can make, comma-separated
    {"upload", 1},           // (hash: String) -> bool: one staged payload's texture, ahead of the apply
};

void method_call(void *userdata, GDExtensionClassInstancePtr instance, const GDExtensionConstVariantPtr *args,
                 GDExtensionInt argc, GDExtensionVariantPtr ret, GDExtensionCallError *error) {
  auto m = static_cast<Method>(reinterpret_cast<intptr_t>(userdata));
  auto *inst = static_cast<Instance *>(instance);
  error->error = GDEXTENSION_CALL_OK;
  if (argc != METHODS[m].args) {
    error->error = argc < METHODS[m].args ? GDEXTENSION_CALL_ERROR_TOO_FEW_ARGUMENTS
                                          : GDEXTENSION_CALL_ERROR_TOO_MANY_ARGUMENTS;
    error->expected = METHODS[m].args;
    return;
  }
  if (m == M_HIT_TEST || m == M_TO_GAME) {
    for (int i = 0; i < 2; ++i) {
      if (!arg_is(args[i], GDEXTENSION_VARIANT_TYPE_FLOAT) && !arg_is(args[i], GDEXTENSION_VARIANT_TYPE_INT)) {
        error->error = GDEXTENSION_CALL_ERROR_INVALID_ARGUMENT;
        error->argument = i;
        error->expected = GDEXTENSION_VARIANT_TYPE_FLOAT;
        return;
      }
    }
  }
  switch (m) {
    case M_OPEN: {
      if (!engine_ready()) {
        ret_string(ret, "rs-core-ext: " + engine.error);
        return;
      }
      if (rsc_op_count() != rsc::OP_COUNT) {
        ret_string(ret, "rs-core-ext: the core's op table does not match the shim's");
        return;
      }
      std::string hsr = arg_string(args[3]);
      if (!rsc_set_hsr(inst->core, reinterpret_cast<const uint8_t *>(hsr.data()), hsr.size())) {
        ret_string(ret, "RS_RECEIVER_HSR must be off or skip-covered-readers");
        return;
      }
      inst->viewport = arg_rid(args[0]);
      inst->root_canvas = arg_rid(args[1]);
      std::string sabotage = arg_string(args[2]);
      rsc_set_sabotage(inst->core, reinterpret_cast<const uint8_t *>(sabotage.data()), sabotage.size());
      ret_string(ret, "");
      return;
    }
    case M_SESSION:
    case M_ACCEPT: {
      if (!arg_is(args[0], GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY)) {
        error->error = GDEXTENSION_CALL_ERROR_INVALID_ARGUMENT;
        error->argument = 0;
        error->expected = GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY;
        return;
      }
      BytesArg data(args[0]);
      int64_t offset = arg_int(args[1]);
      if (offset < 0) offset = static_cast<int64_t>(data.size) + 1;
      if (m == M_SESSION) {
        // Map out-of-range ints to an invalid version before passing them to the core.
        int64_t version = arg_int(args[2]);
        uint32_t v = version >= 0 && version <= 255 ? static_cast<uint32_t>(version) : 0;
        rsc_session(inst->core, data.data, data.size, static_cast<size_t>(offset), v);
      } else {
        rsc_accept(inst->core, data.data, data.size, static_cast<size_t>(offset));
      }
      vt_variant(inst, static_cast<Variant *>(ret));
      return;
    }
    case M_BEGIN_SESSION:
      rsc_begin_session(inst->core);
      ret_int(ret, execute(inst));
      return;
    case M_RESOURCE_PAYLOAD:
      rsc_resource_payload(inst->core);
      text_bytes(inst, static_cast<Variant *>(ret));
      return;
    case M_NEEDED:
      rsc_needed(inst->core);
      vt_variant(inst, static_cast<Variant *>(ret));
      return;
    case M_PROVIDE: {
      std::string hash = arg_string(args[0]);
      BytesArg data(args[1]);
      if (rsc_provide(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size(), data.data,
                      data.size) == 1) {
        ret_string(ret, "");
      } else {
        text_string(inst, static_cast<Variant *>(ret));
      }
      return;
    }
    case M_PROVIDE_LIBRARY: {
      std::string hash = arg_string(args[0]);
      bool ok = arg_bool(args[1]);
      std::string body = arg_string(args[2]);
      rsc_provide_library(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size(), ok ? 1 : 0,
                          reinterpret_cast<const uint8_t *>(body.data()), body.size());
      return;
    }
    case M_APPLY: {
      using clock = std::chrono::steady_clock;
      auto us = [](clock::time_point a, clock::time_point b) {
        return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(b - a).count());
      };
      if (inst->ct_ledger) ++inst->ct_ledger->apply;
      clock::time_point t0 = clock::now();
      if (rsc_apply(inst->core) == 1) {
        clock::time_point t1 = clock::now();
        inst->failed_uploads.clear();
        execute(inst);
        if (!inst->failed_uploads.empty()) {
          rsc_uploads_failed(inst->core, inst->failed_uploads.data(), inst->failed_uploads.size());
          size_t n = 0;
          const uint8_t *refused = rsc_text(inst->core, &n);
          if (n != 0 && !inst->refused_uploads.empty()) inst->refused_uploads += ",";
          inst->refused_uploads.append(reinterpret_cast<const char *>(refused), n);
          execute(inst);
        }
        // Failed uploads can already have cancelled the pending ticket.
        if (inst->failed_bake != 0) {
          if (rsc_background_drawn(inst->core, inst->failed_bake, 0)) execute(inst);
          inst->failed_bake = 0;
        }
        clock::time_point t2 = clock::now();
        vt_variant(inst, static_cast<Variant *>(ret));
        clock::time_point t3 = clock::now();
        inst->apply_plan_us = us(t0, t1);
        inst->apply_execute_us = us(t1, t2);
        inst->apply_stats_us = us(t2, t3);
      } else {
        text_string(inst, static_cast<Variant *>(ret));
      }
      release_pretranscoded(inst);  // G8kf: images of files this apply did not use
      release_early_textures(inst);
      return;
    }
    case M_STAGE: {
      std::string hash = arg_string(args[0]);
      BytesArg data(args[1]);
      if (rsc_stage(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size(), data.data,
                    data.size) == 1) {
        ret_string(ret, "");
      } else {
        text_string(inst, static_cast<Variant *>(ret));
      }
      return;
    }
    case M_UPLOADABLE:
      rsc_uploadable(inst->core);
      text_string(inst, static_cast<Variant *>(ret));
      return;
    case M_UPLOAD: {
      std::string hash = arg_string(args[0]);
      bool made = rsc_upload(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size()) == 1;
      if (made) execute(inst);
      ret_bool(ret, made);
      return;
    }
    case M_UNSTAGE: {
      std::string hash = arg_string(args[0]);
      rsc_unstage(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size());
      return;
    }
    case M_SET_DELIVERY: {
      std::string encodings = arg_string(args[0]);
      std::string gpu_formats = arg_string(args[1]);
      if (rsc_set_delivery(inst->core, reinterpret_cast<const uint8_t *>(encodings.data()),
                           encodings.size(), reinterpret_cast<const uint8_t *>(gpu_formats.data()),
                           gpu_formats.size()) == 1) {
        ret_string(ret, "");
      } else {
        text_string(inst, static_cast<Variant *>(ret));
      }
      return;
    }
    case M_MAX_TEXTURE_SIDE: {
      ret_int(ret, rendering_is_gl_compatibility() ? gl_max_texture_side() : 0);
      return;
    }
    case M_SET_MAX_TEXTURE_SIDE: {
      rsc_set_max_texture_side(inst->core, arg_int(args[0]));
      return;
    }
    case M_SET_VARIANT_UPGRADE: {
      rsc_set_variant_upgrade(inst->core, arg_bool(args[0]) ? 1 : 0);
      return;
    }
    case M_SET_TRANSCODE_LOG: {
      inst->hash_uploads = arg_bool(args[0]);
      return;
    }
    case M_PRETRANSCODE: {
      BytesArg data(args[1]);
      ret_bool(ret, pretranscode_ktx2(data.data, data.size, inst));
      return;
    }
    case M_REFUSE_VARIANT: {
      std::string hash = arg_string(args[0]);
      rsc_refuse_variant(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size());
      return;
    }
    case M_CHECK_VARIANT: {
      std::string hash = arg_string(args[0]);
      BytesArg data(args[1]);
      ret_bool(ret, rsc_check_variant(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size(),
                                      data.data, data.size) != 0);
      return;
    }
    case M_TAKE_REFUSED_UPLOADS: {
      ret_string(ret, inst->refused_uploads);
      inst->refused_uploads.clear();
      return;
    }
    case M_TAKE_TRANSCODES: {
      ret_string(ret, "[" + inst->transcodes + "]");
      inst->transcodes.clear();
      return;
    }
    case M_APPLY_TIMING: {
      auto clamp21 = [](int64_t v) { return v < 0 ? 0 : (v > 0x1FFFFF ? 0x1FFFFF : v); };
      ret_int(ret, clamp21(inst->apply_plan_us) | (clamp21(inst->apply_execute_us) << 21) |
                       (clamp21(inst->apply_stats_us) << 42));
      return;
    }
    case M_DISPOSE: {
      int64_t n = rsc_dispose(inst->core);
      execute(inst);
      release_early_textures(inst);
      if (inst->ct_ledger) std::printf("%s\n", inst->ct_ledger->summary().c_str());
      ret_int(ret, n);
      return;
    }
    case M_STATE_JSON:
      rsc_state_json(inst->core);
      text_string(inst, static_cast<Variant *>(ret));
      return;
    case M_COUNTERS:
      rsc_counters(inst->core);
      vt_variant(inst, static_cast<Variant *>(ret));
      return;
    case M_SET_FULL_SCAN:
      rsc_set_full_scan(inst->core, arg_bool(args[0]) ? 1 : 0);
      return;
    case M_OP_COUNT:
      ret_int(ret, rsc_op_count());
      return;
    case M_SET_DIGEST_DEFERRED:
      rsc_set_digest_deferred(inst->core, arg_bool(args[0]) ? 1 : 0);
      return;
    case M_SET_SUMMARY_UPLOADS:
      rsc_set_summary_uploads(inst->core, arg_bool(args[0]) ? 1 : 0);
      return;
    case M_ENABLE_PARAMETERS_ONLY:
      ret_bool(ret, rsc_enable_parameters_only(inst->core) == 1);
      return;
    case M_SET_STATIC_SHADERS: {
      const rsc_policy policy = {arg_bool(args[0]) ? 1u : 0u, 0, 0};
      ret_bool(ret, rsc_set_policy(inst->core, &policy, sizeof policy) == 1);
      return;
    }
    case M_SET_STATIC_PARTICLES:
      ret_bool(ret, rsc_set_static_particles(inst->core, arg_bool(args[0]) ? 1 : 0) == 1);
      return;
    case M_SET_STATIC_BACKGROUND: {
      bool ok = arg_is(args[1], GDEXTENSION_VARIANT_TYPE_OBJECT) &&
                rsc_set_static_background(inst->core, arg_bool(args[0]) ? 1 : 0) == 1;
      if (ok) {
        if (!inst->background) {
          inst->background = std::make_unique<Variant>();
          gd.variant_new_copy(inst->background.get(), args[1]);
        }
        execute(inst);
      }
      ret_bool(ret, ok);
      return;
    }
    case M_BACKGROUND_DRAWN: {
      bool current = rsc_background_drawn(inst->core, arg_int(args[0]), arg_bool(args[1]) ? 1 : 0) == 1;
      if (current) execute(inst);
      ret_bool(ret, current);
      return;
    }
    case M_STATIC_BACKGROUND_STATS:
      if (rsc_static_background_stats(inst->core)) text_string(inst, static_cast<Variant *>(ret));
      else ret_string(ret, "");
      return;
    case M_ENABLE_RIGID3D:
      ret_bool(ret, rsc_enable_rigid3d(inst->core) == 1);
      return;
    case M_RIGID3D_SUBMITTED:
      rsc_rigid3d_submitted(inst->core);
      return;
    case M_RIGID3D_RESOURCE: {
      std::string hash = arg_string(args[0]);
      rsc_rigid3d_resource(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size());
      vt_variant(inst, static_cast<Variant *>(ret));
      return;
    }
    case M_ENABLE_RIGID3D_MISSING:
      ret_bool(ret, rsc_enable_rigid3d_missing(inst->core) == 1 && rsc_enable_omit_missing(inst->core) == 1);
      return;
    case M_RIGID3D_DRAWN:
      if (rsc_rigid3d_drawn(inst->core) == 1) vt_variant(inst, static_cast<Variant *>(ret));
      else text_string(inst, static_cast<Variant *>(ret));
      return;
    case M_MARK_MISSING: {
      std::string hash = arg_string(args[0]);
      ret_bool(ret, rsc_mark_missing(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size()) == 1);
      return;
    }
    case M_NAMES: {
      std::string hash = arg_string(args[0]);
      ret_bool(ret, rsc_names(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size()) == 1);
      return;
    }
    case M_ENABLE_CANVAS2D:
      rsc_enable_canvas2d(inst->core, static_cast<uint32_t>(arg_int(args[0])), arg_bool(args[1]),
                          arg_bool(args[2]), static_cast<uint64_t>(arg_int(args[3])));
      return;
    case M_SET_DIGEST_POLICY:
      ret_bool(ret, rsc_set_digest_policy(inst->core, static_cast<int32_t>(arg_int(args[0]))) == 1);
      return;
    case M_RECORD_DIGEST: {
      if (!arg_is(args[0], GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY)) {
        error->error = GDEXTENSION_CALL_ERROR_INVALID_ARGUMENT;
        error->argument = 0;
        error->expected = GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY;
        return;
      }
      BytesArg data(args[0]);
      int64_t offset = arg_int(args[1]);
      if (offset < 0) offset = static_cast<int64_t>(data.size) + 1;
      if (rsc_record_digest(inst->core, data.data, data.size, static_cast<size_t>(offset)) == 1) {
        text_string(inst, static_cast<Variant *>(ret));
      } else {
        ret_string(ret, "");
      }
      return;
    }
    case M_TAKE_RELEASED:
      rsc_take_released(inst->core);
      vt_variant(inst, static_cast<Variant *>(ret));
      return;
    case M_CHECK_FETCH: {
      std::string hash = arg_string(args[0]);
      if (rsc_check_fetch(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size()) == 1) {
        ret_string(ret, "");
      } else {
        text_string(inst, static_cast<Variant *>(ret));
      }
      return;
    }
    case M_HINT_SELECT: {
      std::string hash = arg_string(args[0]);
      rsc_hint_select(inst->core, reinterpret_cast<const uint8_t *>(hash.data()), hash.size());
      text_string(inst, static_cast<Variant *>(ret));
      return;
    }
    case M_TRANSPORT_SKIP:
      rsc_transport_skip(inst->core);
      execute(inst);  // restore the retained host pose after a lost transaction
      return;
    case M_DYNAMIC_SHA256:
      rsc_dynamic_sha256(inst->core);
      text_string(inst, static_cast<Variant *>(ret));
      return;
    case M_CODING_OPEN: {
      std::string offer = arg_string(args[0]);
      int64_t max_bytes = arg_int(args[1]);
      if (inst->coding != nullptr) rsc_coding_free(inst->coding);
      inst->coding = rsc_coding_new(reinterpret_cast<const uint8_t *>(offer.data()), offer.size(),
                                    max_bytes > 0 ? static_cast<uint64_t>(max_bytes) : 0);
      inst->coding_out = nullptr;
      inst->coding_out_len = 0;
      return;
    }
    case M_CODING_DECODE: {
      if (inst->coding == nullptr || !arg_is(args[0], GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY)) {
        ret_int(ret, -1);
        return;
      }
      BytesArg data(args[0]);
      const uint8_t *out = nullptr;
      size_t out_len = 0;
      int32_t code = rsc_coding_decode(inst->coding, data.data, data.size, &out, &out_len);
      // A 2 points into `data` (gone after this call): the caller keeps its own message then.
      inst->coding_out = code == 1 ? out : nullptr;
      inst->coding_out_len = code == 1 ? out_len : 0;
      ret_int(ret, code);
      return;
    }
    case M_CODING_OUTPUT: {
      PackedArray arr(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
      arr.fill(inst->coding_out, inst->coding_out_len, 1);
      gd.from[GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY](ret, &arr.p);
      return;
    }
    case M_CODING_SEQ:
      ret_int(ret, inst->coding == nullptr ? 0 : static_cast<int64_t>(rsc_coding_seq(inst->coding)));
      return;
    case M_CODING_ERROR:
    case M_CODING_STATS: {
      if (inst->coding == nullptr) {
        ret_string(ret, "");
        return;
      }
      size_t n = 0;
      const uint8_t *b = m == M_CODING_ERROR ? rsc_coding_error(inst->coding, &n)
                                             : rsc_coding_stats(inst->coding, &n);
      ret_string(ret, std::string(reinterpret_cast<const char *>(b), n));
      return;
    }
    case M_SET_HIT_FILTERS: {
      if (!arg_is(args[0], GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY) ||
          !arg_is(args[1], GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY)) {
        ret_string(ret, "hit-filters: expected PackedInt32Array and PackedByteArray");
        return;
      }
      PackedArray ids(GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY);
      gd.dtor[ids.type](&ids.p);
      gd.to[ids.type](&ids.p, const_cast<GDExtensionVariantPtr>(args[0]));
      int64_t n = 0;
      gd.pi32_size(&ids.p, nullptr, &n, 0);
      BytesArg filters(args[1]);
      if (static_cast<size_t>(n) != filters.size) {
        ret_string(ret, "hit-filters: ids and filters differ in length");
        return;
      }
      int ok = rsc_set_hit_filters(inst->core, n ? static_cast<const uint32_t *>(ids.data()) : nullptr,
                                   filters.data, filters.size);
      if (ok) ret_string(ret, "");
      else text_string(inst, static_cast<Variant *>(ret));
      return;
    }
    case M_HIT_TEST:
      ret_int(ret, rsc_pick(inst->core, static_cast<float>(arg_float(args[0])), static_cast<float>(arg_float(args[1]))));
      return;
    case M_TO_GAME: {
      double point[3];
      bool ok = rsc_to_game(inst->core, static_cast<float>(arg_float(args[0])), static_cast<float>(arg_float(args[1])), point);
      PackedArray out(GDEXTENSION_VARIANT_TYPE_PACKED_FLOAT64_ARRAY);
      out.resize(ok ? 3 : 0);
      if (ok) std::memcpy(out.data(), point, sizeof(point));
      gd.from[out.type](ret, &out.p);
      return;
    }
    case M_CLIENT_HELLO:
    case M_RESOLVE_DESCRIPTOR:
    case M_PARSE_HOST_ERROR:
    case M_ENCODE_ACK:
    case M_SUBPROTOCOL:
    case M_MOVEMENT:
    case M_INPUT_ECHO:
    {
      if (!arg_is(args[0], GDEXTENSION_VARIANT_TYPE_STRING)) {
        ret_string(ret, "{\"error\":\"render-stream client: expected String\"}");
        return;
      }
      const std::string input = arg_string(args[0]);
      const auto *data = reinterpret_cast<const uint8_t *>(input.data());
      // Keep these as direct calls: taking the C ABI functions' addresses makes the wasm
      // side-module linker export them for dynamic linking, beyond rs_core_ext_init.
      switch (m) {
        case M_CLIENT_HELLO:
          rsc_client_hello(inst->core, data, input.size());
          break;
        case M_RESOLVE_DESCRIPTOR:
          rsc_resolve_descriptor(inst->core, data, input.size());
          break;
        case M_PARSE_HOST_ERROR:
          rsc_parse_host_error(inst->core, data, input.size());
          break;
        case M_ENCODE_ACK:
          rsc_encode_ack(inst->core, data, input.size());
          break;
        case M_SUBPROTOCOL:
          rsc_subprotocol(inst->core, data, input.size());
          break;
        case M_MOVEMENT:
          if (rsc_movement(inst->core, data, input.size()) == 1) execute(inst);
          break;
        case M_INPUT_ECHO:
          rsc_input_echo(inst->core, data, input.size());
          break;
        default:
          break;
      }
      text_string(inst, static_cast<Variant *>(ret));
      return;
    }
    case M_COUNT:
      return;
  }
}

void method_ptrcall(void *, GDExtensionClassInstancePtr, const GDExtensionConstTypePtr *, GDExtensionTypePtr) {
  // Both classes are reached through Object.call() only (receiver.gd cannot type them statically).
  std::fprintf(stderr, "[rs_core_ext] ptrcall is not supported\n");
}

// ------------------------------------------------------------------------------ RsWebTransport

// A render-stream session over WebTransport (rs-wt-client, through rsc_wt_*). GDScript only
// forwards. No method waits for the network; freeing the object joins its network threads, and
// deinitialisation joins those of the objects still alive.
struct WtInstance {
  RscWt *wt = nullptr;
};

enum WtMethod : int {
  W_OPEN,
  W_STATE,
  W_CLOSE_CODE,
  W_CLOSE_REASON,
  W_AVAILABLE,
  W_TAKE_MESSAGE,
  W_SEND_TEXT,
  W_CLOSE,
  W_REQUEST_RESOURCE,
  W_CANCEL_RESOURCE,
  W_TAKE_RESPONSE,
  W_CONNECT_OUTCOME,
  W_COUNT,
};

constexpr MethodSpec WT_METHODS[W_COUNT] = {
    {"open", 5},             // (url, certificate_sha256 comma-separated, inbound_bytes, connect_timeout_ms or 0,
                             //   connection_id_prefix as 32 hex digits or "") -> String ("" ok); replaces any connection
    {"state", 0},            // () -> int: a WebSocketPeer.State value
    {"close_code", 0},       // () -> int: -1 until closed
    {"close_reason", 0},     // () -> String
    {"available", 0},        // () -> int: messages waiting
    {"take_message", 0},     // () -> {binary: bool, data: PackedByteArray} or null
    {"send_text", 1},        // (text: String) -> bool
    {"close", 2},            // (code: int, reason: String) -> void
    {"request_resource", 4}, // (path, token, accept_encoding, stall_ms) -> int: the request's id. It fails once nothing
                             //   has arrived for stall_ms; 0 sets no limit
    {"cancel_resource", 1},  // (id: int) -> void
    {"take_response", 0},    // () -> {id, status, coding, data} or {id, error} or null
    {"connect_outcome", 0},  // () -> int: 0 pending, 1 opened, 2 no answer, 3 failed; kept once known
};
// Argument types by method: s String, i int.
constexpr const char *WT_ARGS[W_COUNT] = {"ssiis", "", "", "", "", "", "s", "is", "sssi", "i", "", ""};

// A Dictionary being built as a return value.
struct Dictionary {
  Str d{};
  Dictionary() { gd.ctor[GDEXTENSION_VARIANT_TYPE_DICTIONARY](&d, nullptr); }
  ~Dictionary() { gd.dtor[GDEXTENSION_VARIANT_TYPE_DICTIONARY](&d); }
  Dictionary(const Dictionary &) = delete;
  Dictionary &operator=(const Dictionary &) = delete;
  // Takes `value` over.
  void set(const char *key, Variant &value) {
    Variant k;
    {
      String text{std::string(key)};
      gd.from[GDEXTENSION_VARIANT_TYPE_STRING](&k, &text.s);
    }
    GDExtensionVariantPtr slot = gd.dict_index(&d, &k);
    gd.variant_destroy(slot);
    gd.variant_new_copy(slot, &value);
    gd.variant_destroy(&value);
    gd.variant_destroy(&k);
  }
  void set_int(const char *key, int64_t v) {
    Variant value;
    ret_int(&value, v);
    set(key, value);
  }
  void ret(GDExtensionVariantPtr r) { gd.from[GDEXTENSION_VARIANT_TYPE_DICTIONARY](r, &d); }
};

std::string wt_data_string(RscWt *wt) {
  size_t n = 0;
  const uint8_t *b = rsc_wt_data(wt, &n);
  return std::string(reinterpret_cast<const char *>(b), n);
}

void wt_data_bytes(RscWt *wt, Variant *out) {
  size_t n = 0;
  const uint8_t *b = rsc_wt_data(wt, &n);
  PackedArray arr(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
  arr.fill(b, n, 1);
  gd.from[GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY](out, &arr.p);
}

const uint8_t *utf8(const std::string &s) { return reinterpret_cast<const uint8_t *>(s.data()); }

void wt_method_call(void *userdata, GDExtensionClassInstancePtr instance, const GDExtensionConstVariantPtr *args,
                    GDExtensionInt argc, GDExtensionVariantPtr ret, GDExtensionCallError *error) {
  auto m = static_cast<WtMethod>(reinterpret_cast<intptr_t>(userdata));
  RscWt *wt = static_cast<WtInstance *>(instance)->wt;
  error->error = GDEXTENSION_CALL_OK;
  if (argc != WT_METHODS[m].args) {
    error->error = argc < WT_METHODS[m].args ? GDEXTENSION_CALL_ERROR_TOO_FEW_ARGUMENTS
                                             : GDEXTENSION_CALL_ERROR_TOO_MANY_ARGUMENTS;
    error->expected = WT_METHODS[m].args;
    return;
  }
  for (int a = 0; a < WT_METHODS[m].args; a++) {
    const auto type = WT_ARGS[m][a] == 's' ? GDEXTENSION_VARIANT_TYPE_STRING : GDEXTENSION_VARIANT_TYPE_INT;
    if (!arg_is(args[a], type)) {
      error->error = GDEXTENSION_CALL_ERROR_INVALID_ARGUMENT;
      error->argument = a;
      error->expected = type;
      return;
    }
  }
  switch (m) {
    case W_OPEN: {
      const std::string url = arg_string(args[0]), hashes = arg_string(args[1]);
      const int64_t inbound = arg_int(args[2]), timeout_ms = arg_int(args[3]);
      const std::string prefix = arg_string(args[4]);
      const int ok = rsc_wt_open(wt, utf8(url), url.size(), utf8(hashes), hashes.size(),
                                 static_cast<uint64_t>(inbound > 0 ? inbound : 0),
                                 static_cast<uint32_t>(timeout_ms > 0 ? std::min<int64_t>(timeout_ms, UINT32_MAX) : 0),
                                 utf8(prefix), prefix.size());
      ret_string(ret, ok ? std::string() : wt_data_string(wt));
      return;
    }
    case W_STATE:
      ret_int(ret, rsc_wt_state(wt));
      return;
    case W_CONNECT_OUTCOME:
      ret_int(ret, rsc_wt_connect_outcome(wt));
      return;
    case W_CLOSE_CODE:
      ret_int(ret, rsc_wt_close_info(wt));
      return;
    case W_CLOSE_REASON:
      rsc_wt_close_info(wt);
      ret_string(ret, wt_data_string(wt));
      return;
    case W_AVAILABLE:
      ret_int(ret, static_cast<int64_t>(rsc_wt_available(wt)));
      return;
    case W_TAKE_MESSAGE: {
      const int kind = rsc_wt_take_message(wt);
      if (kind == 0) return;
      Dictionary message;
      Variant binary;
      ret_bool(&binary, kind == 1);
      message.set("binary", binary);
      Variant data;
      wt_data_bytes(wt, &data);
      message.set("data", data);
      message.ret(ret);
      return;
    }
    case W_SEND_TEXT: {
      const std::string text = arg_string(args[0]);
      ret_bool(ret, rsc_wt_send_text(wt, utf8(text), text.size()) == 1);
      return;
    }
    case W_CLOSE: {
      const int64_t code = arg_int(args[0]);
      const std::string reason = arg_string(args[1]);
      rsc_wt_close(wt, static_cast<uint16_t>(code), utf8(reason), reason.size());
      return;
    }
    case W_REQUEST_RESOURCE: {
      const std::string path = arg_string(args[0]), token = arg_string(args[1]), accept = arg_string(args[2]);
      const int64_t stall_ms = arg_int(args[3]);
      ret_int(ret, static_cast<int64_t>(rsc_wt_get(wt, utf8(path), path.size(), utf8(token), token.size(),
                                                   utf8(accept), accept.size(),
                                                   static_cast<uint32_t>(stall_ms > 0 ? std::min<int64_t>(stall_ms, UINT32_MAX) : 0))));
      return;
    }
    case W_CANCEL_RESOURCE:
      rsc_wt_cancel(wt, static_cast<uint64_t>(arg_int(args[0])));
      return;
    case W_TAKE_RESPONSE: {
      uint64_t id = 0;
      uint16_t status = 0;
      uint8_t coding = 0;
      const int kind = rsc_wt_take_response(wt, &id, &status, &coding);
      if (kind == 0) return;
      Dictionary response;
      response.set_int("id", static_cast<int64_t>(id));
      Variant payload;
      if (kind == 1) {
        response.set_int("status", status);
        response.set_int("coding", coding);
        wt_data_bytes(wt, &payload);
        response.set("data", payload);
      } else {
        ret_string(&payload, wt_data_string(wt));
        response.set("error", payload);
      }
      response.ret(ret);
      return;
    }
    case W_COUNT:
      return;
  }
}

// ------------------------------------------------------------------------------ audio

// What a track's streams reach it through. `audio` is null once the track is freed.
struct AudioLink {
  std::mutex mutex;
  RscAudio *audio = nullptr;
};

struct TrackInstance {
  std::shared_ptr<AudioLink> link = std::make_shared<AudioLink>();
};

struct StreamInstance {
  std::shared_ptr<AudioLink> link;  // null for an RsAudioStream no track made: it is silent
};

struct PlaybackInstance {
  RscAudioRender *render = nullptr;  // set before the audio server sees the playback; null is silence
  double rate = 0;
  std::atomic<uint64_t> frames{0};
  std::atomic<uint64_t> mixes{0};
};

// The playbacks and streams alive, for deinitialisation.
std::mutex g_playbacks_mutex;
std::vector<PlaybackInstance *> g_playbacks;
std::atomic<int> g_streams{0};

// A test's preloaded library may export rs_audio_mix_probe to watch what _mix does between its
// entry and its return. Null otherwise.
using MixProbe = void (*)(int entering);
MixProbe g_mix_probe = nullptr;

const char *TRACK_CLASS_NAME = "RsAudioTrack";
const char *STREAM_CLASS_NAME = "RsAudioStream";
const char *PLAYBACK_CLASS_NAME = "RsAudioPlayback";

// The virtual methods' names. A StringName is one pointer to interned data, so they compare as one.
struct VirtualNames {
  StringName start{"_start"}, stop{"_stop"}, is_playing{"_is_playing"}, position{"_get_playback_position"},
      mix{"_mix"}, instantiate{"_instantiate_playback"};
};
std::unique_ptr<VirtualNames> g_virtuals;

bool same_name(GDExtensionConstStringNamePtr a, const StringName &b) {
  return std::memcmp(a, b.ptr(), sizeof(void *)) == 0;
}

// AudioServer.get_mix_rate(), 0 when this engine has another one.
double output_mix_rate() {
  StringName cls("AudioServer"), method("get_mix_rate");
  void *server = gd.global_get_singleton(cls.ptr());
  GDExtensionMethodBindPtr bind =
      server != nullptr ? gd.classdb_get_method_bind(cls.ptr(), method.ptr(), 1740695150) : nullptr;
  double rate = 0;
  if (bind != nullptr) gd.ptrcall(bind, server, nullptr, &rate);
  return rate;
}

GDExtensionObjectPtr make_object(const char *parent_name, const char *class_name, void *instance) {
  StringName parent(parent_name);
  StringName cls(class_name);
  GDExtensionObjectPtr object = gd.construct_object(parent.ptr());
  gd.object_set_instance(object, cls.ptr(), instance);
  return object;
}

GDExtensionObjectPtr make_stream(std::shared_ptr<AudioLink> link) {
  g_streams++;
  return make_object("AudioStream", STREAM_CLASS_NAME, new StreamInstance{std::move(link)});
}

GDExtensionObjectPtr make_playback(PlaybackInstance *playback) {
  {
    std::lock_guard<std::mutex> lock(g_playbacks_mutex);
    g_playbacks.push_back(playback);
  }
  return make_object("AudioStreamPlayback", PLAYBACK_CLASS_NAME, playback);
}

GDExtensionObjectPtr stream_create_instance(void *, GDExtensionBool) { return make_stream(nullptr); }

void stream_free_instance(void *, GDExtensionClassInstancePtr instance) {
  delete static_cast<StreamInstance *>(instance);
  g_streams--;
}

GDExtensionObjectPtr playback_create_instance(void *, GDExtensionBool) { return make_playback(new PlaybackInstance()); }

// The audio server frees a playback on the main thread, after its thread let go of it.
void playback_free_instance(void *, GDExtensionClassInstancePtr instance) {
  auto *p = static_cast<PlaybackInstance *>(instance);
  {
    std::lock_guard<std::mutex> lock(g_playbacks_mutex);
    g_playbacks.erase(std::remove(g_playbacks.begin(), g_playbacks.end(), p), g_playbacks.end());
  }
  if (p->render != nullptr) rsc_audio_render_free(p->render);
  delete p;
}

void stream_instantiate_playback(GDExtensionClassInstancePtr instance, const GDExtensionConstTypePtr *,
                                 GDExtensionTypePtr ret) {
  auto *stream = static_cast<StreamInstance *>(instance);
  auto *playback = new PlaybackInstance();
  playback->rate = output_mix_rate();
  if (stream->link != nullptr) {
    std::lock_guard<std::mutex> lock(stream->link->mutex);
    // Null while another playback holds the render side.
    if (stream->link->audio != nullptr) playback->render = rsc_audio_take_render(stream->link->audio);
  }
  gd.ref_set_object(ret, make_playback(playback));
}

void playback_start(GDExtensionClassInstancePtr, const GDExtensionConstTypePtr *, GDExtensionTypePtr) {}
void playback_stop(GDExtensionClassInstancePtr, const GDExtensionConstTypePtr *, GDExtensionTypePtr) {}

// Always: the player never stops by itself.
void playback_is_playing(GDExtensionClassInstancePtr, const GDExtensionConstTypePtr *, GDExtensionTypePtr ret) {
  *static_cast<GDExtensionBool *>(ret) = 1;
}

void playback_position(GDExtensionClassInstancePtr instance, const GDExtensionConstTypePtr *, GDExtensionTypePtr ret) {
  auto *p = static_cast<PlaybackInstance *>(instance);
  *static_cast<double *>(ret) =
      p->rate > 0 ? static_cast<double>(p->frames.load(std::memory_order_relaxed)) / p->rate : 0.0;
}

// The audio server's thread: no allocation, lock, log or engine call. The rate scale (args[1]) is
// ignored: the track is mixed at the output's rate.
void playback_mix(GDExtensionClassInstancePtr instance, const GDExtensionConstTypePtr *args, GDExtensionTypePtr ret) {
  auto *p = static_cast<PlaybackInstance *>(instance);
  if (g_mix_probe != nullptr) g_mix_probe(1);
  // AudioFrame is two floats, left then right.
  float *out = *static_cast<float *const *>(args[0]);
  const int64_t frames = *static_cast<const int64_t *>(args[2]);
  if (frames > 0) {
    if (p->render != nullptr) {
      rsc_audio_render_mix(p->render, out, static_cast<size_t>(frames));
    } else {
      std::memset(out, 0, static_cast<size_t>(frames) * 2 * sizeof(float));
    }
    p->frames.fetch_add(static_cast<uint64_t>(frames), std::memory_order_relaxed);
  }
  p->mixes.fetch_add(1, std::memory_order_relaxed);
  *static_cast<int64_t *>(ret) = frames;
  if (g_mix_probe != nullptr) g_mix_probe(0);
}

GDExtensionClassCallVirtual stream_virtual(void *, GDExtensionConstStringNamePtr name, uint32_t) {
  return same_name(name, g_virtuals->instantiate) ? stream_instantiate_playback : nullptr;
}

GDExtensionClassCallVirtual playback_virtual(void *, GDExtensionConstStringNamePtr name, uint32_t) {
  if (same_name(name, g_virtuals->mix)) return playback_mix;
  if (same_name(name, g_virtuals->is_playing)) return playback_is_playing;
  if (same_name(name, g_virtuals->start)) return playback_start;
  if (same_name(name, g_virtuals->stop)) return playback_stop;
  if (same_name(name, g_virtuals->position)) return playback_position;
  return nullptr;
}

uint64_t mixes_so_far() {
  std::lock_guard<std::mutex> lock(g_playbacks_mutex);
  uint64_t total = 0;
  for (const PlaybackInstance *p : g_playbacks) total += p->mixes.load(std::memory_order_relaxed);
  return total;
}

// The audio server lets go of a stopped playback only when it next mixes it, and frees it in its own
// teardown, which comes after this deinitialisation. Waits until no playback has been mixed for a
// while, 2 s at most, so that the engine does not stop its driver with one still in its list.
void settle_playbacks() {
  {
    std::lock_guard<std::mutex> lock(g_playbacks_mutex);
    if (g_playbacks.empty()) return;
  }
  using clock = std::chrono::steady_clock;
  const auto deadline = clock::now() + std::chrono::seconds(2);
  auto quiet_since = clock::now();
  uint64_t seen = mixes_so_far();
  // Longer than the period of any audio driver's callback.
  while (clock::now() < deadline && clock::now() - quiet_since < std::chrono::milliseconds(250)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const uint64_t total = mixes_so_far();
    if (total != seen) {
      seen = total;
      quiet_since = clock::now();
    }
  }
}

enum TrackMethod : int {
  A_OPEN,
  A_POLL,
  A_STATE,
  A_REASON,
  A_SET_VOLUME,
  A_SET_OUTPUT_LATENCY,
  A_COUNTERS,
  A_LANE_REPORTS,
  A_CLOSE,
  A_STREAM,
  A_OPEN_WEBSOCKET,
  A_COUNT,
};

constexpr MethodSpec TRACK_METHODS[A_COUNT] = {
    {"open", 6},               // (url, certificate_sha256 comma-separated, connect_timeout_ms or 0, connection_id_prefix
                               //   as 32 hex digits or "", credential, view_token) -> String ("" ok); replaces the track
    {"poll", 0},               // () -> void: once a frame; never blocks
    {"state", 0},              // () -> int: 0 closed, 1 connecting, 2 playing, 3 waiting to reconnect, 4 given up
    {"reason", 0},             // () -> String: why it ended or did not open, or ""
    {"set_volume", 1},         // (volume: float, 0..1) -> void
    {"set_output_latency", 1}, // (seconds: float) -> void
    {"counters", 0},           // () -> Dictionary of ints
    {"lane_reports", 0},       // () -> PackedInt64Array: lane, epoch, block, outcome of each since the last call
    {"close", 0},              // () -> void
    {"stream", 0},             // () -> AudioStream
    {"open_websocket", 6},     // (url ws:// or wss://, resource_base http(s):// on the same host and port,
                               //   connect_timeout_ms or 0, authorities_pem or "", credential, view_token) -> String
};
// Argument types by method: s String, i int, f float.
constexpr const char *TRACK_ARGS[A_COUNT] = {"ssisss", "", "", "", "f", "f", "", "", "", "", "ssisss"};

struct CounterField {
  const char *name;
  uint64_t RscAudioCounters::*field;
};
constexpr CounterField AUDIO_COUNTERS[] = {
    {"voices_refused", &RscAudioCounters::voices_refused},
    {"sample_voices_refused", &RscAudioCounters::sample_voices_refused},
    {"lane_blocks_late", &RscAudioCounters::lane_blocks_late},
    {"lane_blocks_over_limit", &RscAudioCounters::lane_blocks_over_limit},
    {"sample_voices_stopped", &RscAudioCounters::sample_voices_stopped},
    {"samples_unplayable", &RscAudioCounters::samples_unplayable},
    {"sample_fetches_failed", &RscAudioCounters::sample_fetches_failed},
    {"sample_voices_silent", &RscAudioCounters::sample_voices_silent},
    {"overflow_epochs", &RscAudioCounters::overflow_epochs},
    {"lane_reports_lost", &RscAudioCounters::lane_reports_lost},
    {"takes_not_kept", &RscAudioCounters::takes_not_kept},
    {"commands_pending", &RscAudioCounters::commands_pending},
    {"slots_in_use", &RscAudioCounters::slots_in_use},
    {"sample_events_in_use", &RscAudioCounters::sample_events_in_use},
    {"lane_lead_us", &RscAudioCounters::lane_lead_us},
    {"sample_bytes", &RscAudioCounters::sample_bytes},
    {"connections", &RscAudioCounters::connections},
};
static_assert(sizeof(AUDIO_COUNTERS) / sizeof(AUDIO_COUNTERS[0]) * sizeof(uint64_t) == sizeof(RscAudioCounters),
              "a counter has no name");

void track_method_call(void *userdata, GDExtensionClassInstancePtr instance, const GDExtensionConstVariantPtr *args,
                       GDExtensionInt argc, GDExtensionVariantPtr ret, GDExtensionCallError *error) {
  auto m = static_cast<TrackMethod>(reinterpret_cast<intptr_t>(userdata));
  auto *inst = static_cast<TrackInstance *>(instance);
  RscAudio *audio = inst->link->audio;
  error->error = GDEXTENSION_CALL_OK;
  if (argc != TRACK_METHODS[m].args) {
    error->error = argc < TRACK_METHODS[m].args ? GDEXTENSION_CALL_ERROR_TOO_FEW_ARGUMENTS
                                                : GDEXTENSION_CALL_ERROR_TOO_MANY_ARGUMENTS;
    error->expected = TRACK_METHODS[m].args;
    return;
  }
  for (int a = 0; a < TRACK_METHODS[m].args; a++) {
    const char kind = TRACK_ARGS[m][a];
    const auto type = kind == 's'   ? GDEXTENSION_VARIANT_TYPE_STRING
                      : kind == 'i' ? GDEXTENSION_VARIANT_TYPE_INT
                                    : GDEXTENSION_VARIANT_TYPE_FLOAT;
    if (!arg_is(args[a], type) && !(kind == 'f' && arg_is(args[a], GDEXTENSION_VARIANT_TYPE_INT))) {
      error->error = GDEXTENSION_CALL_ERROR_INVALID_ARGUMENT;
      error->argument = a;
      error->expected = type;
      return;
    }
  }
  switch (m) {
    case A_OPEN:
    case A_OPEN_WEBSOCKET: {
      // The second is the certificate hashes or the resource base, the fourth the connection ID
      // prefix or the authorities.
      const std::string url = arg_string(args[0]), second = arg_string(args[1]);
      const int64_t timeout_ms = arg_int(args[2]);
      const std::string fourth = arg_string(args[3]), credential = arg_string(args[4]), view = arg_string(args[5]);
      const auto timeout = static_cast<uint32_t>(timeout_ms > 0 ? std::min<int64_t>(timeout_ms, UINT32_MAX) : 0);
      const double mix_rate = output_mix_rate();
      const auto rate = static_cast<uint32_t>(mix_rate > 0 ? std::lround(mix_rate) : 0);
      const auto open = m == A_OPEN ? rsc_audio_open : rsc_audio_open_websocket;
      const int ok = open(audio, utf8(url), url.size(), utf8(second), second.size(), timeout, utf8(fourth),
                          fourth.size(), utf8(credential), credential.size(), utf8(view), view.size(), rate);
      if (ok) {
        ret_string(ret, std::string());
        return;
      }
      size_t n = 0;
      const uint8_t *reason = rsc_audio_reason(audio, &n);
      ret_string(ret, std::string(reinterpret_cast<const char *>(reason), n));
      return;
    }
    case A_POLL:
      rsc_audio_poll(audio);
      return;
    case A_STATE:
      ret_int(ret, rsc_audio_state(audio));
      return;
    case A_REASON: {
      size_t n = 0;
      const uint8_t *reason = rsc_audio_reason(audio, &n);
      ret_string(ret, std::string(reinterpret_cast<const char *>(reason), n));
      return;
    }
    case A_SET_VOLUME:
      rsc_audio_set_volume(audio, arg_float(args[0]));
      return;
    case A_SET_OUTPUT_LATENCY:
      rsc_audio_set_output_latency(audio, arg_float(args[0]));
      return;
    case A_COUNTERS: {
      RscAudioCounters counters{};
      rsc_audio_counters(audio, &counters);
      Dictionary out;
      for (const CounterField &c : AUDIO_COUNTERS) out.set_int(c.name, static_cast<int64_t>(counters.*c.field));
      out.ret(ret);
      return;
    }
    case A_LANE_REPORTS: {
      size_t words = 0;
      const int64_t *reports = rsc_audio_take_lane_reports(audio, &words);
      PackedArray arr(GDEXTENSION_VARIANT_TYPE_PACKED_INT64_ARRAY);
      arr.fill(reports, words * sizeof(int64_t), sizeof(int64_t));
      gd.from[GDEXTENSION_VARIANT_TYPE_PACKED_INT64_ARRAY](ret, &arr.p);
      return;
    }
    case A_CLOSE:
      rsc_audio_close(audio);
      return;
    case A_STREAM: {
      GDExtensionObjectPtr stream = make_stream(inst->link);
      gd.from[GDEXTENSION_VARIANT_TYPE_OBJECT](ret, &stream);  // takes the first reference
      return;
    }
    case A_COUNT:
      return;
  }
}

GDExtensionObjectPtr track_create_instance(void *, GDExtensionBool) {
  auto *inst = new TrackInstance();
  inst->link->audio = rsc_audio_new();
  return make_object("RefCounted", TRACK_CLASS_NAME, inst);
}

// Joins the track's network threads. A playback that still mixes its sound then mixes silence.
void track_free_instance(void *, GDExtensionClassInstancePtr instance) {
  auto *inst = static_cast<TrackInstance *>(instance);
  {
    std::lock_guard<std::mutex> lock(inst->link->mutex);
    rsc_audio_free(inst->link->audio);
    inst->link->audio = nullptr;
  }
  delete inst;
}

// ------------------------------------------------------------------------------ class

const char *CLASS_NAME = "RsCore";
const char *WT_CLASS_NAME = "RsWebTransport";

GDExtensionObjectPtr create_instance(void *, GDExtensionBool) {
  StringName parent("RefCounted");
  StringName cls(CLASS_NAME);
  GDExtensionObjectPtr object = gd.construct_object(parent.ptr());
  auto *inst = new Instance();
  const char *ledger = std::getenv("RS_RECEIVER_RID_LEDGER");
  if (ledger != nullptr && std::strcmp(ledger, "1") == 0) {
    inst->ct_ledger = std::make_unique<CtLedger>();
    inst->shader_ledger = std::make_unique<ShaderCodeLedger>();
  }
  inst->core = rsc_new();
  rsc_set_gl_compatibility(inst->core, rendering_is_gl_compatibility() ? 1 : 0);  // PFB
  gd.object_set_instance(object, cls.ptr(), inst);
  return object;
}

void free_instance(void *, GDExtensionClassInstancePtr instance) {
  release_pretranscoded(static_cast<Instance *>(instance));
  auto *inst = static_cast<Instance *>(instance);
  if (inst->coding != nullptr) rsc_coding_free(inst->coding);
  if (inst->background) {
    rsc_dispose(inst->core);
    execute(inst);
    gd.variant_destroy(inst->background.get());
  }
  rsc_free(inst->core);
  delete inst;
}

GDExtensionObjectPtr wt_create_instance(void *, GDExtensionBool) {
  StringName parent("RefCounted");
  StringName cls(WT_CLASS_NAME);
  GDExtensionObjectPtr object = gd.construct_object(parent.ptr());
  auto *inst = new WtInstance();
  inst->wt = rsc_wt_new();
  gd.object_set_instance(object, cls.ptr(), inst);
  return object;
}

void wt_free_instance(void *, GDExtensionClassInstancePtr instance) {
  auto *inst = static_cast<WtInstance *>(instance);
  rsc_wt_free(inst->wt);
  delete inst;
}

void register_class(const char *class_name, GDExtensionClassCreateInstance2 create,
                    GDExtensionClassFreeInstance release, const MethodSpec *methods, int count,
                    GDExtensionClassMethodCall call, const char *parent_name = "RefCounted",
                    GDExtensionClassGetVirtual2 virtuals = nullptr) {
  StringName cls(class_name);
  StringName parent(parent_name);
  GDExtensionClassCreationInfo5 info{};
  info.is_exposed = true;
  info.create_instance_func = create;
  info.free_instance_func = release;
  info.get_virtual_func = virtuals;
  gd.register_class(gd.library, cls.ptr(), parent.ptr(), &info);
  for (int i = 0; i < count; i++) {
    StringName name(methods[i].name);
    StringName empty("");
    std::vector<StringName *> arg_names;
    std::vector<GDExtensionPropertyInfo> args(static_cast<size_t>(methods[i].args));
    std::vector<GDExtensionClassMethodArgumentMetadata> meta(args.size(), GDEXTENSION_METHOD_ARGUMENT_METADATA_NONE);
    Str hint{};
    gd.string_utf8(&hint, "", 0);
    for (size_t a = 0; a < args.size(); a++) {
      std::string an = "arg" + std::to_string(a);
      arg_names.push_back(new StringName(an.c_str()));
      args[a].type = GDEXTENSION_VARIANT_TYPE_NIL;
      args[a].name = const_cast<void *>(arg_names.back()->ptr());
      args[a].class_name = const_cast<void *>(empty.ptr());
      args[a].hint = 0;
      args[a].hint_string = &hint;
      args[a].usage = 6 | 131072;  // PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_NIL_IS_VARIANT
    }
    GDExtensionPropertyInfo ret{};
    ret.type = GDEXTENSION_VARIANT_TYPE_NIL;
    ret.name = const_cast<void *>(empty.ptr());
    ret.class_name = const_cast<void *>(empty.ptr());
    ret.hint_string = &hint;
    ret.usage = 6 | 131072;
    GDExtensionClassMethodInfo mi{};
    mi.name = const_cast<void *>(name.ptr());
    mi.method_userdata = reinterpret_cast<void *>(static_cast<intptr_t>(i));
    mi.call_func = call;
    mi.ptrcall_func = method_ptrcall;
    mi.method_flags = GDEXTENSION_METHOD_FLAGS_DEFAULT;
    mi.has_return_value = true;
    mi.return_value_info = &ret;
    mi.return_value_metadata = GDEXTENSION_METHOD_ARGUMENT_METADATA_NONE;
    mi.argument_count = static_cast<uint32_t>(args.size());
    mi.arguments_info = args.data();
    mi.arguments_metadata = meta.data();
    gd.register_method(gd.library, cls.ptr(), &mi);
    for (StringName *s : arg_names) delete s;
    gd.dtor[GDEXTENSION_VARIANT_TYPE_STRING](&hint);
  }
}

bool load(GDExtensionInterfaceGetProcAddress get, GDExtensionClassLibraryPtr library) {
  gd.library = library;
  bool ok = true;
  if (auto version = reinterpret_cast<GDExtensionInterfaceGetGodotVersion2>(get("get_godot_version2"))) {
    GDExtensionGodotVersion2 engine{};
    version(&engine);
    host_shapes.set_engine(engine.major, engine.minor);
  }
  ok &= bind(get, "global_get_singleton", &gd.global_get_singleton);
  ok &= bind(get, "classdb_get_method_bind", &gd.classdb_get_method_bind);
  ok &= bind(get, "object_method_bind_ptrcall", &gd.ptrcall);
  ok &= bind(get, "object_destroy", &gd.object_destroy);
  ok &= bind(get, "object_set_instance", &gd.object_set_instance);
  ok &= bind(get, "ref_set_object", &gd.ref_set_object);
  ok &= bind(get, "classdb_construct_object2", &gd.construct_object);
  ok &= bind(get, "classdb_register_extension_class5", &gd.register_class);
  ok &= bind(get, "classdb_register_extension_class_method", &gd.register_method);
  ok &= bind(get, "classdb_unregister_extension_class", &gd.unregister_class);
  ok &= bind(get, "string_name_new_with_latin1_chars", &gd.string_name_latin1);
  ok &= bind(get, "string_name_new_with_utf8_chars_and_len", &gd.string_name_utf8);
  ok &= bind(get, "string_new_with_utf8_chars_and_len2", &gd.string_utf8);
  ok &= bind(get, "string_to_utf8_chars", &gd.string_to_utf8);
  ok &= bind(get, "variant_new_nil", &gd.variant_new_nil);
  ok &= bind(get, "variant_call", &gd.variant_call);
  ok &= bind(get, "variant_new_copy", &gd.variant_new_copy);
  ok &= bind(get, "variant_destroy", &gd.variant_destroy);
  ok &= bind(get, "print_error", &gd.print_error);
  ok &= bind(get, "variant_get_type", &gd.variant_get_type);
  ok &= bind(get, "get_variant_from_type_constructor", &gd.get_from_type);
  ok &= bind(get, "get_variant_to_type_constructor", &gd.get_to_type);
  ok &= bind(get, "variant_get_ptr_constructor", &gd.get_ptr_constructor);
  ok &= bind(get, "variant_get_ptr_destructor", &gd.get_ptr_destructor);
  ok &= bind(get, "variant_get_ptr_builtin_method", &gd.get_builtin_method);
  ok &= bind(get, "packed_byte_array_operator_index", &gd.pba_index);
  ok &= bind(get, "packed_byte_array_operator_index_const", &gd.pba_index_const);
  ok &= bind(get, "packed_int32_array_operator_index", &gd.pi32_index);
  ok &= bind(get, "packed_int64_array_operator_index", &gd.pi64_index);
  ok &= bind(get, "packed_float32_array_operator_index", &gd.pf32_index);
  ok &= bind(get, "packed_float64_array_operator_index", &gd.pf64_index);
  ok &= bind(get, "packed_vector2_array_operator_index", &gd.pv2_index);
  ok &= bind(get, "packed_vector3_array_operator_index", &gd.pv3_index);
  ok &= bind(get, "packed_vector4_array_operator_index", &gd.pv4_index);
  ok &= bind(get, "packed_color_array_operator_index", &gd.pcolor_index);
  ok &= bind(get, "dictionary_operator_index", &gd.dict_index);
  if (!ok) return false;
  for (int t = 1; t < GDEXTENSION_VARIANT_TYPE_VARIANT_MAX; t++) {
    auto type = static_cast<GDExtensionVariantType>(t);
    gd.from[t] = gd.get_from_type(type);
    gd.to[t] = gd.get_to_type(type);
    gd.ctor[t] = gd.get_ptr_constructor(type, 0);
    gd.dtor[t] = gd.get_ptr_destructor(type);
  }
  // Builtin methods need StringNames, which need the destructors just fetched.
  const GDExtensionVariantType packed[] = {
      GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY,    GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY,
      GDEXTENSION_VARIANT_TYPE_PACKED_INT64_ARRAY,   GDEXTENSION_VARIANT_TYPE_PACKED_FLOAT32_ARRAY,
      GDEXTENSION_VARIANT_TYPE_PACKED_FLOAT64_ARRAY, GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR2_ARRAY,
      GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR3_ARRAY, GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR4_ARRAY,
      GDEXTENSION_VARIANT_TYPE_PACKED_COLOR_ARRAY,
  };
  StringName resize("resize"), size("size"), push_back("push_back");
  for (auto t : packed) {
    gd.resize[t] = gd.get_builtin_method(t, resize.ptr(), 848867239);
    if (gd.resize[t] == nullptr) return false;
  }
  gd.pba_size = gd.get_builtin_method(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY, size.ptr(), 3173160232);
  gd.pi32_size = gd.get_builtin_method(GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY, size.ptr(), 3173160232);
  gd.array_push_back = gd.get_builtin_method(GDEXTENSION_VARIANT_TYPE_ARRAY, push_back.ptr(), 3316032543);
  gd.strings_push_back =
      gd.get_builtin_method(GDEXTENSION_VARIANT_TYPE_PACKED_STRING_ARRAY, push_back.ptr(), 816187996);
  return gd.pi32_size != nullptr && gd.pba_size != nullptr && gd.array_push_back != nullptr && gd.strings_push_back != nullptr;
}

bool g_loaded = false;

void initialize(void *, GDExtensionInitializationLevel level) {
  if (level != GDEXTENSION_INITIALIZATION_SCENE || !g_loaded) return;
  register_class(CLASS_NAME, create_instance, free_instance, METHODS, M_COUNT, method_call);
  register_class(WT_CLASS_NAME, wt_create_instance, wt_free_instance, WT_METHODS, W_COUNT, wt_method_call);
  register_class(TRACK_CLASS_NAME, track_create_instance, track_free_instance, TRACK_METHODS, A_COUNT,
                 track_method_call);
  g_virtuals = std::make_unique<VirtualNames>();
  register_class(STREAM_CLASS_NAME, stream_create_instance, stream_free_instance, nullptr, 0, nullptr,
                 "AudioStream", stream_virtual);
  register_class(PLAYBACK_CLASS_NAME, playback_create_instance, playback_free_instance, nullptr, 0, nullptr,
                 "AudioStreamPlayback", playback_virtual);
#ifndef _WIN32
  g_mix_probe = reinterpret_cast<MixProbe>(dlsym(RTLD_DEFAULT, "rs_audio_mix_probe"));
#endif
}

void unregister_class(const char *class_name) {
  StringName cls(class_name);
  gd.unregister_class(gd.library, cls.ptr());
}

void deinitialize(void *, GDExtensionInitializationLevel level) {
  if (level != GDEXTENSION_INITIALIZATION_SCENE || !g_loaded) return;
  // No network thread may outlive the library, whatever objects are still alive. The one that does,
  // an audio track's name lookup, pinned the library first.
  rsc_wt_shutdown();
  rsc_audio_shutdown();
  settle_playbacks();
  // The engine frees a playback or stream that is still alive later, through its class, so such a
  // class stays registered. At exit the library is closed only after the audio server is gone.
  bool playbacks_alive = false;
  {
    std::lock_guard<std::mutex> lock(g_playbacks_mutex);
    playbacks_alive = !g_playbacks.empty();
  }
  const bool streams_alive = g_streams.load() > 0;
  if (!playbacks_alive) unregister_class(PLAYBACK_CLASS_NAME);
  if (!streams_alive) unregister_class(STREAM_CLASS_NAME);
  if (!playbacks_alive && !streams_alive) g_virtuals.reset();
  unregister_class(TRACK_CLASS_NAME);
  unregister_class(WT_CLASS_NAME);
  unregister_class(CLASS_NAME);
}

}  // namespace

extern "C" __attribute__((visibility("default"))) GDExtensionBool rs_core_ext_init(
    GDExtensionInterfaceGetProcAddress get_proc_address, GDExtensionClassLibraryPtr library,
    GDExtensionInitialization *init) {
  g_loaded = load(get_proc_address, library);
  if (!g_loaded) {
    std::fprintf(stderr, "[rs_core_ext] the engine lacks %s; RsCore is not registered\n",
                 g_missing.empty() ? "a builtin method" : g_missing.c_str());
    return false;
  }
  init->initialize = initialize;
  init->deinitialize = deinitialize;
  init->userdata = nullptr;
  init->minimum_initialization_level = GDEXTENSION_INITIALIZATION_SCENE;
  return true;
}
