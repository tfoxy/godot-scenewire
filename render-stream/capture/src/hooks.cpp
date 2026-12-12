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
#include "rs_gate8_policy.h"
#include "rs_mirror.h"
#include "rs_standby.h"
#include "rs_particles_shim.h"
#include "rs_registry.h"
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
#include "rs_texture_worker.h"
#include "rs_variant.h"

namespace grc {

namespace {

// Exact 4.5.1 signatures from servers/rendering_server.h, with the implicit
// `this` made explicit. A wrong signature would corrupt arguments, so each one
// names its source line. Default arguments do not exist at the ABI level; enums
// are passed as their 4-byte underlying integer; `const T &` is a pointer.
//
// --- gate -1 (required) ------------------------------------------------------
//
//   1581: virtual void canvas_item_add_rect(RID, const Rect2 &, const Color &, bool) = 0;
using FnAddRect = void (*)(void *, RID, const Rect2 *, const Color *, bool);
//   1583: virtual void canvas_item_add_texture_rect(RID, const Rect2 &, RID, bool,
//                                                   const Color &, bool) = 0;
using FnAddTextureRect = void (*)(void *, RID, const Rect2 *, RID, bool, const Color *, bool);
//   1584: virtual void canvas_item_add_texture_rect_region(RID, const Rect2 &, RID,
//                                                          const Rect2 &, const Color &, bool,
//                                                          bool) = 0;
using FnAddTextureRectRegion = void (*)(void *, RID, const Rect2 *, RID, const Rect2 *,
                                        const Color *, bool, bool);
//   1585: virtual void canvas_item_add_msdf_texture_rect_region(RID, const Rect2 &, RID,
//                                                               const Rect2 &, const Color &,
//                                                               int, float, float) = 0;
using FnAddMsdfTextureRectRegion = void (*)(void *, RID, const Rect2 *, RID, const Rect2 *,
                                            const Color *, int, float, float);
//   1589: virtual void canvas_item_add_polygon(RID, const Vector<Point2> &, const Vector<Color> &,
//                                              const Vector<Point2> &, RID) = 0;
using FnAddPolygon = void (*)(void *, RID, const Vector<Point2> *, const Vector<Color> *,
                              const Vector<Point2> *, RID);
//   136: virtual RID texture_2d_create(const Ref<Image> &) = 0;
using FnTexture2dCreate = RID (*)(void *, const Ref *);
//   144: virtual void texture_2d_update(RID, const Ref<Image> &, int) = 0;
using FnTexture2dUpdate = void (*)(void *, RID, const Ref *, int);
//   161: virtual void texture_set_path(RID p_texture, const String &p_path) = 0;
//   (G8kc, calibrator 10: the engine calls it after texture_2d_create with the res:// path,
//   compressed_texture.cpp:91-96, :158-161; installed only under GRC_TEXTURE_CACHE_DIR)
using FnTextureSetPath = void (*)(void *, RID, const void *);
//   159: virtual void texture_set_size_override(RID p_texture, int p_width, int p_height) = 0;
//   (render-stream-15.md "Size override": installed only under GRC_STREAM_VERSION=15)
using FnTextureSetSizeOverride = void (*)(void *, RID, int, int);
//   virtual void canvas_item_set_canvas_group_mode(RID p_item, CanvasGroupMode p_mode,
//       float p_clear_margin = 5.0, bool p_fit_empty = false, float p_fit_margin = 0.0,
//       bool p_blur_mipmaps = false) = 0;
//   (CG1, slot 495, render-stream-10.md "Capture": installed only under GRC_STREAM_VERSION=10;
//   canvas_item_set_copy_to_backbuffer, slot 484, is FnSetCustomRect's shape)
using FnSetCanvasGroupMode = void (*)(void *, RID, int32_t, float, bool, float, bool);
//   1780: virtual void draw(bool p_swap_buffers = true, double frame_step = 0.0) = 0;
//   (P3-CK, slot 552, render-stream-10.md "Shader time": installed only under
//   GRC_STREAM_VERSION=10; its frame_step is the step RasterizerGLES3::begin_frame adds to TIME)
using FnDraw = void (*)(void *, bool, double);
//   1770: virtual void free(RID) = 0;
using FnFree = void (*)(void *, RID);
//
// --- PM1 (render-stream-11.md "As built (PM1)"): the multimesh API, rendering_server.h:466-517,
// installed only under GRC_STREAM_VERSION=11 (hooks_plan) ----------------------------------------
//
//   468: virtual RID multimesh_create() = 0;                                   (FnCreate)
//   484: virtual void multimesh_allocate_data(RID p_multimesh, int p_instances,
//            MultimeshTransformFormat p_transform_format, bool p_use_colors = false,
//            bool p_use_custom_data = false, bool p_use_indirect = false) = 0;
using FnMultimeshAllocateData = void (*)(void *, RID, int, int32_t, bool, bool, bool);
//   487: virtual void multimesh_set_mesh(RID p_multimesh, RID p_mesh) = 0;     (FnSetMaterial)
//   488: virtual void multimesh_instance_set_transform(RID p_multimesh, int p_index,
//            const Transform3D &p_transform) = 0;
using FnMultimeshSetTransform = void (*)(void *, RID, int, const Transform3D *);
//   489: virtual void multimesh_instance_set_transform_2d(RID p_multimesh, int p_index,
//            const Transform2D &p_transform) = 0;
using FnMultimeshSetTransform2d = void (*)(void *, RID, int, const Transform2D *);
//   490: virtual void multimesh_instance_set_color(RID p_multimesh, int p_index,
//            const Color &p_color) = 0;
//   491: virtual void multimesh_instance_set_custom_data(RID p_multimesh, int p_index,
//            const Color &p_color) = 0;
using FnMultimeshSetColor = void (*)(void *, RID, int, const Color *);
//   496: virtual void multimesh_set_custom_aabb(RID p_mesh, const AABB &p_aabb) = 0;
//        (FnMeshSetCustomAabb)
//   504: virtual void multimesh_set_buffer(RID p_multimesh, const Vector<float> &p_buffer) = 0;
using FnMultimeshSetBuffer = void (*)(void *, RID, const Vector<float> *);
//   510: virtual void multimesh_set_buffer_interpolated(RID p_multimesh,
//            const Vector<float> &p_buffer_curr, const Vector<float> &p_buffer_prev) = 0;
using FnMultimeshSetBufferInterpolated = void (*)(void *, RID, const Vector<float> *,
                                                  const Vector<float> *);
//   511: virtual void multimesh_set_physics_interpolated(RID p_multimesh,
//            bool p_interpolated) = 0;                                           (FnRidBool)
//   515: virtual void multimesh_set_visible_instances(RID p_multimesh, int p_visible) = 0;
//        (FnRidInt)
//
// --- PM5 (render-stream-12.md "Calibration"): the particles API, rendering_server.h:770-842,
// installed only under GRC_STREAM_VERSION=12 (hooks_plan) ------------------------------------
//
//   particles_create (FnCreate); set_mode/set_transform_align/set_draw_order (FnRidEnum);
//   set_emitting/set_one_shot/set_use_local_coordinates/set_interpolate/set_fractional_delta
//   (FnRidBool); set_amount/set_fixed_fps/set_draw_passes (FnRidInt); set_seed (FnRidU32);
//   set_process_material/set_subemitter (FnSetMaterial); request_process/restart (FnRidOnly);
//   set_custom_aabb (FnMeshSetCustomAabb); and:
using FnRidFloat = void (*)(void *, RID, float);     // amount_ratio, request_process_time, ...
using FnRidDouble = void (*)(void *, RID, double);   // lifetime, pre_process_time, speed_scale
using FnParticlesSetTrails = void (*)(void *, RID, bool, float);
using FnParticlesSetTrailBindPoses = void (*)(void *, RID, const Vector<Transform3D> *);
using FnParticlesEmit = void (*)(void *, RID, const Transform3D *, const Vector3 *, const Color *,
                                 const Color *, uint32_t);
using FnParticlesSetDrawPassMesh = void (*)(void *, RID, int, RID);
using FnParticlesSetTransform3d = void (*)(void *, RID, const Transform3D *);
using FnParticlesSetVector3 = void (*)(void *, RID, const Vector3 *);
//
// --- after gate -1 (optional) ------------------------------------------------
//
//   1590: virtual void canvas_item_add_triangle_array(RID, const Vector<int> &,
//             const Vector<Point2> &, const Vector<Color> &, const Vector<Point2> &,
//             const Vector<int> &, const Vector<float> &, RID, int) = 0;
using FnAddTriangleArray = void (*)(void *, RID, const Vector<int32_t> *, const Vector<Point2> *,
                                    const Vector<Color> *, const Vector<Point2> *,
                                    const Vector<int32_t> *, const Vector<float> *, RID, int);
//   1591: virtual void canvas_item_add_mesh(RID, const RID &, const Transform2D &, const Color &,
//                                           RID) = 0;   (the mesh RID is by REFERENCE)
using FnAddMesh = void (*)(void *, RID, const RID *, const Transform2D *, const Color *, RID);
//   1592: virtual void canvas_item_add_multimesh(RID, RID, RID) = 0;
using FnAddMultimesh = void (*)(void *, RID, RID, RID);
//   1587: virtual void canvas_item_add_nine_patch(RID, const Rect2 &, const Rect2 &, RID,
//             const Vector2 &, const Vector2 &, NinePatchAxisMode, NinePatchAxisMode, bool,
//             const Color &) = 0;
using FnAddNinePatch = void (*)(void *, RID, const Rect2 *, const Rect2 *, RID, const Vector2 *,
                                const Vector2 *, int32_t, int32_t, bool, const Color *);
//   1588: virtual void canvas_item_add_primitive(RID, const Vector<Point2> &,
//             const Vector<Color> &, const Vector<Point2> &, RID) = 0;
using FnAddPrimitive = void (*)(void *, RID, const Vector<Point2> *, const Vector<Color> *,
                                const Vector<Point2> *, RID);
//   1578: virtual void canvas_item_add_line(RID, const Point2 &, const Point2 &, const Color &,
//                                           float, bool) = 0;
using FnAddLine = void (*)(void *, RID, const Point2 *, const Point2 *, const Color *, float, bool);
//   1579: virtual void canvas_item_add_polyline(RID, const Vector<Point2> &,
//                                               const Vector<Color> &, float, bool) = 0;
using FnAddPolyline = void (*)(void *, RID, const Vector<Point2> *, const Vector<Color> *, float,
                               bool);
//   1582: virtual void canvas_item_add_circle(RID, const Point2 &, float, const Color &,
//                                             bool) = 0;
using FnAddCircle = void (*)(void *, RID, const Point2 *, float, const Color *, bool);
//   1594: virtual void canvas_item_add_set_transform(RID, const Transform2D &) = 0;
//   1561: virtual void canvas_item_set_transform(RID, const Transform2D &) = 0;
using FnItemTransform = void (*)(void *, RID, const Transform2D *);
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
//    417: virtual void mesh_add_surface(RID, const SurfaceData &) = 0;
using FnMeshAddSurface = void (*)(void *, RID, const SurfaceDataPrefix *);
//    429: virtual void mesh_surface_update_vertex_region(RID, int, int, const Vector<uint8_t> &) = 0;
//    430: virtual void mesh_surface_update_attribute_region(RID, int, int,
//                                                          const Vector<uint8_t> &) = 0;
using FnMeshUpdateRegion = void (*)(void *, RID, int, int, const Vector<uint8_t> *);
//    441: virtual void mesh_set_custom_aabb(RID, const AABB &) = 0;
using FnMeshSetCustomAabb = void (*)(void *, RID, const AABB *);
//    231: virtual RID shader_create_from_code(const String &, const String &) = 0;
//         (Strings not decoded)
using FnShaderCreateFromCode = RID (*)(void *, const void *, const void *);
//    233: virtual void shader_set_code(RID, const String &) = 0;   (String not decoded)
using FnShaderSetCode = void (*)(void *, RID, const void *);
//    267: virtual void material_set_param(RID, const StringName &, const Variant &) = 0;
//         (StringName and Variant not decoded)
using FnMaterialSetParam = void (*)(void *, RID, const void *, const void *);
//
// --- calibrator 3 (optional): gate 0's retained canvas mirror -----------------
//
//   1033: virtual void viewport_set_canvas_transform(RID p_viewport, RID p_canvas,
//                                                    const Transform2D &p_offset) = 0;
using FnViewportSetCanvasTransform = void (*)(void *, RID, RID, const Transform2D *);
//   1556: virtual void canvas_item_set_visible(RID p_item, bool p_visible) = 0;
//   1562: virtual void canvas_item_set_clip(RID p_item, bool p_clip) = 0;
//   1569: virtual void canvas_item_set_draw_behind_parent(RID p_item, bool p_enable) = 0;
//   1600: virtual void canvas_item_set_z_as_relative_to_parent(RID p_item, bool p_enable) = 0;
using FnRidBool = void (*)(void *, RID, bool);
//   1564: virtual void canvas_item_set_custom_rect(RID p_item, bool p_custom_rect,
//                                                  const Rect2 &p_rect = Rect2()) = 0;
using FnSetCustomRect = void (*)(void *, RID, bool, const Rect2 *);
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
//   1541: virtual void canvas_texture_set_channel(RID p_canvas_texture,
//                                                 CanvasTextureChannel p_channel, RID p_texture) = 0;
using FnCanvasTextureShading = void (*)(void *, RID, const Color *, float);
using FnCanvasTextureSetChannel = void (*)(void *, RID, int32_t, RID);
//   1586: virtual void canvas_item_add_lcd_texture_rect_region(RID p_item, const Rect2 &p_rect,
//             RID p_texture, const Rect2 &p_src_rect, const Color &p_modulate = Color(1, 1, 1)) = 0;
using FnAddLcdTextureRectRegion = void (*)(void *, RID, const Rect2 *, RID, const Rect2 *,
                                           const Color *);
//
// --- calibrator 6 (optional): clip_ignore (typed until G5d, a /4 command
// since) -----------------------------------------------------------------------------------
//
//   1595: virtual void canvas_item_add_clip_ignore(RID p_item, bool p_ignore) = 0;
//         (FnRidBool: the same ABI as canvas_item_set_clip)
//
// --- calibrator 7 (optional): -- two silent holes closed
// (draw_multiline / draw_dashed_line's canvas_item_add_multiline, and a loaded ArrayMesh's
// mesh_create_from_surfaces), typed refusals (particles, animation slice, skeleton attach), and
// the remaining mesh region/removal hooks ---------------------------------------------------
//
//    396: virtual RID mesh_create_from_surfaces(const Vector<SurfaceData> &, int) = 0;
using FnMeshCreateFromSurfaces = RID (*)(void *, const Vector<SurfaceDataPrefix> *, int32_t);
//    431: virtual void mesh_surface_update_skin_region(RID, int, int, const Vector<uint8_t> &) = 0;
//    432: virtual void mesh_surface_update_index_region(RID, int, int, const Vector<uint8_t> &) = 0;
//         (FnMeshUpdateRegion: the same ABI as the vertex/attribute region updates)
//    449: virtual void mesh_surface_remove(RID, int) = 0;
//         (FnRidInt: the same ABI as canvas_item_set_z_index / canvas_item_set_draw_index)
//   1580: virtual void canvas_item_add_multiline(RID, const Vector<Point2> &, const Vector<Color> &,
//             float = -1.0, bool = false) = 0;
//         (FnAddPolyline: the same ABI as canvas_item_add_polyline)
//   1593: virtual void canvas_item_add_particles(RID, RID, RID) = 0;
//         (FnAddMultimesh: the same ABI as canvas_item_add_multimesh)
//   1596: virtual void canvas_item_add_animation_slice(RID, double, double, double, double) = 0;
using FnAddAnimationSlice = void (*)(void *, RID, double, double, double, double);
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
//    265: virtual void material_set_shader(RID, RID) = 0;
//   1645: virtual void canvas_light_attach_to_canvas(RID, RID) = 0;
//         (FnSetMaterial: the same ABI as canvas_item_set_material)
//   1528: virtual void canvas_set_modulate(RID, const Color &) = 0;
//         (FnSetModulate: the same ABI as canvas_item_set_modulate)
//   1610: virtual void canvas_item_set_use_parent_material(RID, bool) = 0;
//         (FnRidBool: the same ABI as canvas_item_set_clip)
//   1612: virtual void canvas_item_set_instance_shader_parameter(RID, const StringName &,
//                                                                const Variant &) = 0;
//         (FnMaterialSetParam: the same ABI as material_set_param)
//
// --- calibrator 9 (optional): CanvasLayer attach/stacking/removal,
// canvas-item mirroring/repeat and the root's global canvas transform. Decoded and hook-logged
// them; each also taps the mirror (render-stream/6). canvas_set_item_mirroring's REAL ABI takes two RIDs (p_canvas, p_item),
// not the one the protocol notes' shorthand describes -- confirmed against
// ../../../godot-4.5.1-stable/servers/rendering_server.h:1526, trusted over a secondary description per
// the repository rule to prefer the local Godot sources -----------------------------------------------------------------
//
//   1032: virtual void viewport_remove_canvas(RID p_viewport, RID p_canvas) = 0;
//         (FnSetMaterial: the same ABI as viewport_attach_canvas)
//   1043: virtual void viewport_set_global_canvas_transform(RID, const Transform2D &) = 0;
using FnViewportSetGlobalCanvasTransform = void (*)(void *, RID, const Transform2D *);
//   1044: virtual void viewport_set_canvas_stacking(RID p_viewport, RID p_canvas, int p_layer,
//                                                   int p_sublayer) = 0;
using FnViewportSetCanvasStacking = void (*)(void *, RID, RID, int32_t, int32_t);
//   1526: virtual void canvas_set_item_mirroring(RID p_canvas, RID p_item,
//                                                const Point2 &p_mirroring) = 0;
using FnCanvasSetItemMirroring = void (*)(void *, RID, RID, const Point2 *);
//   1527: virtual void canvas_set_item_repeat(RID p_item, const Point2 &p_repeat_size,
//                                             int p_repeat_times) = 0;
using FnCanvasSetItemRepeat = void (*)(void *, RID, const Point2 *, int32_t);
//   1529: virtual void canvas_set_parent(RID p_canvas, RID p_parent, float p_scale) = 0;
using FnCanvasSetParent = void (*)(void *, RID, RID, float);
//
// --- VS2 (viewport-surfaces-design.md Q3a): family `viewport`, planned by capability (every
// GRC_STREAM_VERSION) unless GRC_VIEWPORTS=off --------------------------------------------------
//
//    140: virtual RID texture_proxy_create(RID p_base) = 0;
//   1016: virtual RID viewport_get_texture(RID p_viewport) const = 0;
using FnRidToRid = RID (*)(void *, RID);
//    147: virtual void texture_proxy_update(RID p_texture, RID p_proxy_to) = 0;
//    984: virtual void viewport_set_parent_viewport(RID p_viewport, RID p_parent_viewport) = 0;
//   1029: virtual void viewport_attach_camera(RID p_viewport, RID p_camera) = 0;
//   1030: virtual void viewport_set_scenario(RID p_viewport, RID p_scenario) = 0;
//   1448: virtual void instance_set_scenario(RID p_instance, RID p_scenario) = 0;
//         (FnSetMaterial: two RIDs)
//    944: virtual RID viewport_create() = 0;
//         (FnCreate)
//    982: virtual void viewport_set_size(RID p_viewport, int p_width, int p_height) = 0;
using FnViewportSetSize = void (*)(void *, RID, int, int);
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
  // CG1 (render-stream-10.md "Capture", calibrator 9 record slots 484/495): conditional, see
  // hooks_plan
  kSetCopyToBackbuffer,
  kSetCanvasGroupMode,
  // P3-CK (render-stream-10.md "Shader time", record slot 552): conditional, see hooks_plan
  kDraw,
  // PM1 (render-stream-11.md "As built (PM1)", calibrator record slots 102-126): conditional, see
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
  // PM5 (render-stream-12.md "Calibration", calibrator record slots 223-258): conditional, see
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
  // UIT (render-stream-11.md "As built (UIT)", record slot 461): conditional like PM1's, /11 only
  kSetUseIdentityTransform,
  // render-stream-15.md "Size override": conditional, /15 only (hooks_plan)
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
  kHookCount,
};

constexpr HookId kFirstMultimeshHook = kMultimeshCreate;
constexpr HookId kLastMultimeshHook = kMultimeshSetVisibleInstances;
bool is_multimesh_hook(size_t id) { return id >= kFirstMultimeshHook && id <= kLastMultimeshHook; }
constexpr HookId kFirstParticlesHook = kParticlesCreate;
constexpr HookId kLastParticlesHook = kParticlesSetInterpToEnd;
bool is_particles_hook(size_t id) { return id >= kFirstParticlesHook && id <= kLastParticlesHook; }
constexpr HookId kFirstViewportHook = kTextureProxyCreate;
constexpr HookId kLastViewportHook = kInstanceSetScenario;
constexpr size_t kViewportHookCount = 20;
static_assert(kLastViewportHook - kFirstViewportHook + 1 == kViewportHookCount,
              "family `viewport` is twenty contiguous hooks");
bool is_viewport_hook(size_t id) { return id >= kFirstViewportHook && id <= kLastViewportHook; }

void *g_original[kHookCount] = {};
HookAdmission g_attachment_admission;
HookAdmission g_lean_admission;
std::atomic<uint64_t> g_hook_entries{0};
std::atomic<uint64_t> g_count[kHookCount];
bool g_omitted[kHookCount] = {};
size_t g_hooks_total = kHookCount;
bool g_skipped[kHookCount] = {};  // conditional hooks left out by configuration (not omitted)
// render-stream-15.md: texture_set_size_override is planned (GRC_STREAM_VERSION=15), so an adopted
// texture takes the logical size the registry kept for it.
bool g_size_override_hooked = false;
void adopt_size_override(uint64_t rid);
// PM1: all twelve multimesh hooks are planned (hooks_plan), so canvas_item_add_multimesh records
// /11's add_multimesh command (multimesh_hooks_planned()).
bool g_multimesh_hooked = false;
// PM1 (`mm-hook-census`): per hook id, the multimesh calls the mirror saw, accepted and changed.
#if SCENEWIRE_DEV_PATHS
std::atomic<uint64_t> g_mm_seen[kHookCount];
std::atomic<uint64_t> g_mm_accepted[kHookCount];
std::atomic<uint64_t> g_mm_changed[kHookCount];
#endif
// PM5: all 33 particles hooks are planned (GRC_STREAM_VERSION=12), so canvas_item_add_particles
// records /12's add_particles command (hooks_particles_planned()); and the census counters.
bool g_particles_hooked = false;
#if SCENEWIRE_DEV_PATHS
std::atomic<uint64_t> g_pt_seen[kHookCount];
std::atomic<uint64_t> g_pt_accepted[kHookCount];
std::atomic<uint64_t> g_pt_changed[kHookCount];
#endif
std::vector<std::string> g_planned_names;
std::vector<std::string> g_omitted_names;
// VS2 (family `viewport`): GRC_VIEWPORTS!=off (set before hooks_plan; off: the twenty hooks are
// skipped), all twenty planned (hooks_viewports_planned()), viewports live (speaks /16 and all
// planned; hooks_set_viewports_live, at load: the registry records the two new kinds only then,
// standby included), and GRC_VIEWPORT_SABOTAGE=no-adjacency (never on the wire).
bool g_viewports_enabled = true;
bool g_viewports_hooked = false;
std::atomic<bool> g_viewports_live{false};
bool g_viewport_no_adjacency = false;

std::atomic<uint64_t> g_frame{1};
// VS5: hooks_set_log_frame's override of the hook log's main-thread frame (0: none).
std::atomic<uint64_t> g_log_frame{0};

template <typename Fn>
Fn original(HookId id) {
  return reinterpret_cast<Fn>(g_original[id]);
}

// VS2 "Hooks layer adjacency": every hooked call on this thread, in order (bump() is the first
// thing each counted thunk does).
thread_local uint64_t t_hook_seq GRC_INITIAL_EXEC_TLS = 0;

void bump(HookId id) {
  g_count[id].fetch_add(1, std::memory_order_relaxed);
  ++t_hook_seq;
}

// the registry's create tap, beside bump() in every tracked
// create hook and at the same guard level (t_internal creates are neither counted nor recorded).
// GRC_ADOPT=off: one relaxed load and a predictable branch.
void registry_create(uint64_t rid, rs::RegistryKind kind) {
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

struct HeldVariant {
  alignas(8) unsigned char data[40] = {};  // a Variant (24 B; 40 B on a double-precision build)
  bool made = false;
  // LS0: the held type cannot own an Object (anything but Object, Callable, Signal, Dictionary and
  // Array), so destroying it cannot free one and re-enter a hook: the registry may store a later
  // value over it under its lock.
  bool plain = false;
  HeldVariant() = default;
  HeldVariant(const HeldVariant &) = delete;
  HeldVariant &operator=(const HeldVariant &) = delete;
  ~HeldVariant() {
    if (made && g_iface.variant_destroy != nullptr) g_iface.variant_destroy(data);
  }
};

rs::RegistryValue registry_held_string(const void *string) {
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

bool variant_type_plain(GDExtensionVariantType type) {
  return type != GDEXTENSION_VARIANT_TYPE_OBJECT && type != GDEXTENSION_VARIANT_TYPE_CALLABLE &&
         type != GDEXTENSION_VARIANT_TYPE_SIGNAL && type != GDEXTENSION_VARIANT_TYPE_DICTIONARY &&
         type != GDEXTENSION_VARIANT_TYPE_ARRAY;
}

rs::RegistryValue registry_held_variant(const void *variant, GDExtensionVariantType type) {
  if (variant == nullptr || g_iface.variant_new_copy == nullptr) {
    return nullptr;
  }
  auto held = std::make_shared<HeldVariant>();
  g_iface.variant_new_copy(held->data, variant);
  held->made = true;
  held->plain = variant_type_plain(type);
  return rs::RegistryValue(held, held->data);
}

// LS0: the registry's store-over-the-latest-value hook (rs::RegistryOverwrite). `held` is a
// registry-only HeldVariant; both it and the new value must be plain.
bool registry_overwrite_variant(const void *held, const void *variant) {
  HeldVariant *h = const_cast<HeldVariant *>(static_cast<const HeldVariant *>(held));
  const GDExtensionVariantType type = g_iface.variant_get_type(const_cast<GDExtensionVariantPtr>(variant));
  if (!h->made || !h->plain || !variant_type_plain(type)) {
    return false;
  }
  g_iface.variant_destroy(h->data);
  g_iface.variant_new_copy(h->data, variant);
  return true;
}

// LS0: a StringName copy that keeps a parameter name's identity (its data pointer) naming one string.
struct HeldStringName {
  alignas(8) unsigned char data[8] = {};
  bool made = false;
  HeldStringName() = default;
  HeldStringName(const HeldStringName &) = delete;
  HeldStringName &operator=(const HeldStringName &) = delete;
  ~HeldStringName() {
    if (made) {
      const GDExtensionPtrDestructor dtor =
          g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME);
      if (dtor != nullptr) dtor(data);
    }
  }
};

rs::RegistryValue registry_held_string_name(const void *name) {
  if (g_iface.variant_get_ptr_constructor == nullptr) {
    return nullptr;
  }
  const GDExtensionPtrConstructor copy =
      g_iface.variant_get_ptr_constructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME, 1);
  if (copy == nullptr) {
    return nullptr;
  }
  auto held = std::make_shared<HeldStringName>();
  const GDExtensionConstTypePtr args[1] = {name};
  copy(held->data, args);
  held->made = true;
  return rs::RegistryValue(held, held->data);
}

// A StringName is one pointer to the engine's interned data: equal pointers are equal names.
std::uintptr_t string_name_key(const void *name) {
  return name == nullptr ? 0 : *static_cast<const std::uintptr_t *>(name);
}

// LAR3: material_set_param into the registry as the server keeps it (material_storage.cpp): NIL
// and RID() erase the parameter, an Object is refused (no change), anything else is the value.
// LS0: the name is interned by the StringName's identity, and a plain value is stored over the
// parameter's previous one in place; the first sighting of a name decodes it once.
void registry_param(uint64_t material, const void *name, const void *value) {
  if (value == nullptr || g_iface.variant_get_type == nullptr) {
    return;
  }
  const GDExtensionVariantType type =
      g_iface.variant_get_type(const_cast<GDExtensionVariantPtr>(value));
  if (type == GDEXTENSION_VARIANT_TYPE_OBJECT) {
    return;
  }
  bool erase = type == GDEXTENSION_VARIANT_TYPE_NIL;
  if (type == GDEXTENSION_VARIANT_TYPE_RID && g_iface.get_variant_to_type_constructor != nullptr) {
    uint64_t id = 0;
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_RID)(
        &id, const_cast<GDExtensionVariantPtr>(value));
    erase = id == 0;
  }
  const std::uintptr_t key = string_name_key(name);
  rs::RegistryName interned;
  if (!erase) {
    switch (rs::registry_note_param_fast(material, key, value, &registry_overwrite_variant,
                                         &interned)) {
      case rs::RegistryParamFast::Recorded:
        return;
      case rs::RegistryParamFast::NeedValue:
        rs::registry_note_material_param(material, interned, registry_held_variant(value, type));
        return;
      case rs::RegistryParamFast::NeedName:
        break;
    }
  }
  interned = rs::registry_name_find(key);
  if (!interned) {
    interned = rs::registry_name_intern(key, rs::decode_string_name(name),
                                        key != 0 ? registry_held_string_name(name) : nullptr);
  }
  if (erase) {
    rs::registry_note_material_param(material, interned, nullptr);
    return;
  }
  rs::RegistryValue held = registry_held_variant(value, type);
  if (held != nullptr) {
    rs::registry_note_material_param(material, interned, std::move(held));
  }
}

uint64_t current_frame() { return g_frame.load(std::memory_order_relaxed); }

// P3-TM: the session carries the host's shader time (render-stream/10), so the D11 scan does not
// type TIME as a reason (hooks_set_shader_time_carried).
std::atomic<bool> g_shader_time_carried{false};

// --- capture storage ---------------------------------------------------------

constexpr size_t kMaxRects = 64;
constexpr size_t kMaxPolygons = 16;
constexpr size_t kMaxTextures = 32;
constexpr size_t kMaxPolygonPoints = 64;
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
void zero(Key *key) {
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

std::mutex g_mutex;

// GRC_VALIDATION_LOG. Off (the default) skips the validation
// logs: log_entry and the entries its callers build for it, the geometry pre-copies, the direct
// g_mutex sites below (rects, polygons, texture creates and updates) and the image facts read for
// them. They fill counters.json `captured`; validation runners set `on` and assert
// counters.json `validation_log`. Functional state the arm uses (g_mesh_buffers, registry paths)
// is not gated. Set once at SCENE initialisation, before the vtable is patched.
#if SCENEWIRE_DEV_PATHS
bool g_validation_logs = false;
#else
constexpr bool g_validation_logs = false;
#endif

// Records `entry` (under g_mutex): bumps an identical entry, or appends a new
// one while there is room, or counts it as dropped.
template <typename Entry>
void log_entry_impl(Log<Entry> *log, Entry entry) {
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

// Copies at most kMaxElements elements of an engine Vector and returns its full size.
template <typename T>
int64_t copy_head(const Vector<T> *vector, std::vector<T> *out) {
  if (vector == nullptr) {
    return 0;
  }
  const int64_t total = vector->size();
  const int64_t limit = total < static_cast<int64_t>(kMaxElements)
                            ? total
                            : static_cast<int64_t>(kMaxElements);
  if (limit > 0) {
    out->assign(vector->ptr(), vector->ptr() + limit);
  }
  return total;
}

template <typename T>
bool same_bits(const std::vector<T> &a, const std::vector<T> &b) {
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

std::vector<RectCapture> g_rects;
std::vector<PolygonCapture> g_polygons;
std::vector<ImageCapture> g_creates;
std::vector<ImageCapture> g_updates;

Log<GeometryEntry> g_triangle_arrays;
Log<GeometryEntry> g_primitives;
Log<GeometryEntry> g_polylines;
Log<PodEntry<NinePatchKey>> g_nine_patches;
Log<PodEntry<LineKey>> g_lines;
Log<PodEntry<CircleKey>> g_circles;
Log<PodEntry<ItemTransformKey>> g_add_set_transforms;
Log<PodEntry<ItemTransformKey>> g_set_transforms;
Log<PodEntry<ItemColorKey>> g_set_modulates;
Log<PodEntry<AddMeshKey>> g_add_meshes;
Log<PodEntry<RidTripleKey>> g_add_multimeshes;
Log<PodEntry<RidTripleKey>> g_canvas_item_creates;
Log<PodEntry<RidTripleKey>> g_canvas_item_clears;
Log<PodEntry<RidTripleKey>> g_set_materials;
Log<PodEntry<RidTripleKey>> g_mesh_creates;
Log<PodEntry<MeshSurfaceKey>> g_mesh_surfaces;
Log<PodEntry<RegionKey>> g_vertex_regions;
Log<PodEntry<RegionKey>> g_attribute_regions;
Log<PodEntry<RidTripleKey>> g_mesh_clears;
Log<PodEntry<MeshAabbKey>> g_mesh_aabbs;
Log<PodEntry<RidTripleKey>> g_shader_creates;
Log<PodEntry<RidTripleKey>> g_shader_codes;
Log<PodEntry<RidTripleKey>> g_material_params;
Log<PodEntry<RidTripleKey>> g_frees;
Log<PodEntry<RidTripleKey>> g_viewport_attaches;
Log<PodEntry<ViewportCanvasTransformKey>> g_viewport_canvas_transforms;
Log<PodEntry<RidTripleKey>> g_canvas_creates;
Log<PodEntry<RidTripleKey>> g_set_parents;
Log<PodEntry<ItemValueKey>> g_set_visibles;
Log<PodEntry<ItemValueKey>> g_set_clips;
Log<PodEntry<ItemCustomRectKey>> g_set_custom_rects;
Log<PodEntry<ItemColorKey>> g_set_self_modulates;
Log<PodEntry<ItemValueKey>> g_set_visibility_layers;
Log<PodEntry<ItemValueKey>> g_set_z_indices;
Log<PodEntry<ItemValueKey>> g_set_draw_indices;
Log<PodEntry<ItemValueKey>> g_set_z_as_relatives;
Log<PodEntry<ItemValueKey>> g_set_draw_behinds;
// calibrator 5
Log<PodEntry<TextureRectKey>> g_texture_rects{{}, 0, kMaxTextureRectEntries, {}};
Log<PodEntry<TextureRectRegionKey>> g_texture_rect_regions{{}, 0, kMaxTextureRectEntries, {}};
Log<PodEntry<MsdfRectKey>> g_msdf_rects{{}, 0, kMaxTextureRectEntries, {}};
Log<PodEntry<RidTripleKey>> g_placeholder_creates;
Log<PodEntry<RidTripleKey>> g_texture_replaces;
Log<PodEntry<ItemValueKey>> g_viewport_texture_filters;
Log<PodEntry<ItemValueKey>> g_viewport_texture_repeats;
Log<PodEntry<RidTripleKey>> g_canvas_texture_creates;
Log<PodEntry<ChannelKey>> g_canvas_texture_channels;
Log<PodEntry<ItemValueKey>> g_canvas_texture_filters;
Log<PodEntry<ItemValueKey>> g_canvas_texture_repeats;
Log<PodEntry<ItemValueKey>> g_item_texture_filters;
Log<PodEntry<ItemValueKey>> g_item_texture_repeats;
Log<PodEntry<LcdRectKey>> g_lcd_rects;
// calibrator 6
Log<PodEntry<ItemValueKey>> g_clip_ignores;
// calibrator 7
Log<PodEntry<RidTripleKey>> g_mesh_create_from_surfaces_calls;
Log<PodEntry<RegionKey>> g_skin_regions, g_index_regions;
Log<PodEntry<ItemValueKey>> g_mesh_surface_removes;
Log<GeometryEntry> g_multilines;
Log<PodEntry<RidTripleKey>> g_add_particles;
Log<PodEntry<AnimationSliceKey>> g_animation_slices;
Log<PodEntry<RidTripleKey>> g_attach_skeletons;
// calibrator 8
Log<PodEntry<RidTripleKey>> g_shader_create_calls;
Log<PodEntry<ShaderDefaultTextureKey>> g_shader_default_textures;
Log<PodEntry<RidTripleKey>> g_material_create_calls;
Log<PodEntry<MaterialShaderKey>> g_material_create_from_shader_calls;
Log<PodEntry<RidTripleKey>> g_material_set_shaders;
Log<PodEntry<ItemColorKey>> g_canvas_set_modulates;
Log<PodEntry<ItemValueKey>> g_set_use_parent_materials;
Log<PodEntry<RidTripleKey>> g_set_instance_shader_parameters;
Log<PodEntry<RidTripleKey>> g_canvas_light_attaches;
// calibrator 9
Log<PodEntry<RidTripleKey>> g_viewport_remove_canvases;
Log<PodEntry<ViewportTransformKey>> g_viewport_global_canvas_transforms;
Log<PodEntry<CanvasStackingKey>> g_canvas_stackings;
Log<PodEntry<CanvasItemMirroringKey>> g_canvas_item_mirrorings;
Log<PodEntry<CanvasItemRepeatKey>> g_canvas_item_repeats;
Log<PodEntry<CanvasParentKey>> g_canvas_set_parents;

template <typename Key>
PodEntry<Key> pod(const Key &key) {
  PodEntry<Key> entry;
  std::memcpy(static_cast<void *>(&entry.key), &key, sizeof(Key));
  return entry;
}

PodEntry<RidTripleKey> rids(uint64_t a, uint64_t b = 0, uint64_t c = 0) {
  RidTripleKey key;
  zero(&key);
  key.a = a;
  key.b = b;
  key.c = c;
  return pod(key);
}

PodEntry<ItemValueKey> item_value(RID item, int64_t value) {
  ItemValueKey key;
  zero(&key);
  key.item = item.id;
  key.value = value;
  return pod(key);
}

// --- the render-stream mirror tap ---------------------------------------------
//
// With no stream (mirror disabled) every tap is one atomic load, and the hooks
// behave exactly as at gate -1. The tap never blocks or alters the forwarded
// call.

extern thread_local bool t_offmain_standby GRC_INITIAL_EXEC_TLS;
void test_arm_access();

bool streaming() { return rs::mirror_enabled() && !t_offmain_standby; }

rs::Mirror &mirror() { test_arm_access(); return rs::mirror_instance(); }

rs2::Xform to_xform(const Transform2D &t) {
  return {t.columns[0].x, t.columns[0].y, t.columns[1].x, t.columns[1].y, t.columns[2].x,
          t.columns[2].y};
}

rs2::Color4 to_color(const Color &c) { return {c.r, c.g, c.b, c.a}; }

rs2::Rect4 to_rect(const Rect2 &r) { return {r.position.x, r.position.y, r.size.x, r.size.y}; }

// Every hooked draw op the wire has no command for: recorded as an unsupported command.
void tap_unsupported(RID item, const char *op) {
  if (streaming()) {
    mirror().add_unsupported(item.id, op, current_frame());
  }
}

// render-stream/4: every array argument of an immediate geometry op is
// copied WHOLE here, on the calling thread, through the two-word Vector ABI (CoW-shared, so a
// later caller write cannot change what was copied). counters.json keeps its own 64-element
// truncation; the wire never does.
rs2::Point2 to_point(const Point2 &p) { return {p.x, p.y}; }

std::vector<rs2::Point2> whole_points(const Vector<Point2> *vector) {
  std::vector<rs2::Point2> out;
  if (vector == nullptr) {
    return out;
  }
  const int64_t n = vector->size();
  out.reserve(static_cast<size_t>(n > 0 ? n : 0));
  for (int64_t i = 0; i < n; ++i) {
    out.push_back(to_point(vector->ptr()[i]));
  }
  return out;
}

std::vector<rs2::Color4> whole_colors(const Vector<Color> *vector) {
  std::vector<rs2::Color4> out;
  if (vector == nullptr) {
    return out;
  }
  const int64_t n = vector->size();
  out.reserve(static_cast<size_t>(n > 0 ? n : 0));
  for (int64_t i = 0; i < n; ++i) {
    out.push_back(to_color(vector->ptr()[i]));
  }
  return out;
}

std::vector<int32_t> whole_ints(const Vector<int32_t> *vector) {
  std::vector<int32_t> out;
  if (vector != nullptr && vector->size() > 0) {
    out.assign(vector->ptr(), vector->ptr() + vector->size());
  }
  return out;
}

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

ImageBinds g_image_binds;

// HTR (rs_texture_release.h): the capture-owned 1x1 FORMAT_L8 Image a released create forwards in
// place of the game's. Made once on the main thread before the vptr store and kept (heap, so no
// static destructor runs it after the engine is gone) until deinitialize; a hook only copies its
// pointer into a Ref the engine then references (SafeRefCount), and the dummy duplicates it.
RefHolder *g_release_placeholder = nullptr;  // its object is rs::texture_release_placeholder()

bool same_rect_capture(const RectCapture &a, const RectCapture &b) {
  return a.item == b.item && a.antialiased == b.antialiased &&
         std::memcmp(&a.rect, &b.rect, sizeof(Rect2)) == 0 &&
         std::memcmp(&a.color, &b.color, sizeof(Color)) == 0;
}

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

ImageFacts read_image(const Ref *image) {
  ImageFacts facts;
  if (image == nullptr || image->object == nullptr || !g_image_binds.available) {
    return facts;
  }
  int64_t value = 0;
  bool ok = true;
  ok = ok && call_int_getter(g_image_binds.get_width, image->object, &value);
  facts.width = ok ? value : -1;
  ok = ok && call_int_getter(g_image_binds.get_height, image->object, &value);
  facts.height = ok ? value : -1;
  ok = ok && call_int_getter(g_image_binds.get_format, image->object, &value);
  facts.format = ok ? value : -1;
  ok = ok && call_int_getter(g_image_binds.get_data_size, image->object, &value);
  facts.data_size = ok ? value : -1;
  facts.ok = ok;
  if (ok && g_image_binds.has_mipmaps != nullptr) {
    // A bool return: ptrcall writes one byte into the zeroed slot.
    value = 0;
    if (call_int_getter(g_image_binds.has_mipmaps, image->object, &value)) {
      facts.mipmaps_known = true;
      facts.mipmaps = (value & 0xff) != 0;
    }
  }
  return facts;
}

rs::RegistryTextureFacts to_registry_facts(const ImageFacts &facts) {
  rs::RegistryTextureFacts out;
  if (facts.ok && facts.mipmaps_known && facts.width >= 1 && facts.width <= 65535 &&
      facts.height >= 1 && facts.height <= 65535 && facts.format >= 0 &&
      facts.format < rs::kImageFormatCount) {
    out.width = static_cast<int32_t>(facts.width);
    out.height = static_cast<int32_t>(facts.height);
    out.format = static_cast<int32_t>(facts.format);
    out.mipmaps = facts.mipmaps;
    out.known = true;
  }
  return out;
}

ImageCapture describe_image(const ImageFacts &facts, uint64_t rid, int64_t layer) {
  return {rid,         current_frame(), layer,        facts.ok,
          facts.width, facts.height,    facts.format, facts.data_size};
}

// --- texture payloads ------------------------
//
// With a stream enabled, texture_2d_create and texture_2d_update copy the Image
// bytes into a canonical GRT1 payload and hash it, on the calling thread
// (loader threads included), before the call is forwarded. No engine reference
// is kept. G2a logs the copy (evidence/resources.jsonl) and keeps no payload;
// G2b2's texture mirror will.

struct ResourcePolicy {
  rs::FormatPolicy formats;
  uint64_t max_payload_bytes = rs::kDefaultMaxPayloadBytes;
};

ResourcePolicy g_resource_policy;
std::thread::id g_main_thread;
std::atomic<int> g_offmain_inflight{0};
// G8kw (rs_texture_worker.h): GRC_TEXTURE_WORKERS's worker count (0: sync, the default) and
// GRC_TEXTURE_WORKER_MIN_BYTES, set at arm and cleared at stream finish by the main thread while
// loader threads may be inside a texture hook, hence atomics.
std::atomic<int> g_texture_workers{0};
std::atomic<uint64_t> g_texture_worker_min_bytes{0};

// The dummy server retains no current image after an update or replace. Keep only an engine
// reference here; all reference operations and image getters run outside the registry lock.
struct HeldImage {
  void *slot = nullptr;
  ~HeldImage() { if (slot) g_iface.ref_set_object(&slot, nullptr); }
};

rs::RegistryValue held_image_ref(void *object) {
  auto h = std::make_shared<HeldImage>();
  g_iface.ref_set_object(&h->slot, object);
  return rs::RegistryValue(h, g_iface.ref_get_object(&h->slot));
}

rs::RegistryValue held_image_get(void *server, uint64_t rid) {
  if (g_image_binds.texture_2d_get == nullptr) return nullptr;
  auto h = std::make_shared<HeldImage>();
  const GDExtensionConstTypePtr args[] = {&rid};
  g_iface.object_method_bind_ptrcall(g_image_binds.texture_2d_get, server, args, &h->slot);
  return rs::RegistryValue(h, g_iface.ref_get_object(&h->slot));
}

void hold_image_facts(rs::RegistryHoldInput *in, const ImageFacts &f) {
  in->width = f.width;
  in->height = f.height;
  in->format = f.format;
  in->mipmaps = f.mipmaps;
  in->bytes = f.data_size;
}

void hold_note_update(uint64_t rid, const Ref *image, int layer) {
  rs::RegistryHoldInput in;
  in.source = rs::HoldSource::Update;
  in.frame = current_frame();
  if (layer != 0) {
    in.pre = rs::HoldSkip::NotTexture2d;
  } else {
    const ImageFacts f = read_image(image);
    hold_image_facts(&in, f);
    in.pre = rs::hold_image_decision(image && image->object, f.ok && f.mipmaps_known,
                                     f.format, f.data_size);
    if (in.pre == rs::HoldSkip::None) {
      in.image = held_image_ref(image->object);
      if (!in.image) in.pre = rs::HoldSkip::NoImage;
    }
  }
  rs::registry_note_texture_update(rid, &in);
}

void hold_note_replace(void *self, uint64_t a, uint64_t b) {
  rs::RegistryHoldInput in;
  in.source = rs::HoldSource::Replace;
  in.frame = current_frame();
  const bool off_main = std::this_thread::get_id() != g_main_thread;
  in.thread = off_main ? 1 : 0;
  // Off-main getters wait on the main thread's queue; only a pending create can supply content.
  if (off_main) {
    in.pre = rs::HoldSkip::OffmainReplace;
  } else {
    in.image = held_image_get(self, b);
    const Ref image{const_cast<void *>(in.image.get())};
    const ImageFacts f = read_image(&image);
    hold_image_facts(&in, f);
    in.pre = rs::hold_image_decision(image.object != nullptr, f.ok && f.mipmaps_known,
                                     f.format, f.data_size);
    if (in.pre != rs::HoldSkip::None) in.image.reset();
  }
  rs::registry_note_replace(a, b, &in);
}

[[gnu::noinline]] void hold_note_offmain_create(uint64_t rid, const Ref *image,
                                              const ImageFacts &facts) {
  if (std::this_thread::get_id() == g_main_thread) return;
  if (!rs::hold_active()) return;
  rs::RegistryHoldInput in;
  in.frame = current_frame();
  hold_image_facts(&in, facts);
  in.pre = rs::hold_image_decision(image && image->object, facts.ok && facts.mipmaps_known,
                                   facts.format, facts.data_size);
  if (in.pre == rs::HoldSkip::None) {
    in.image = held_image_ref(image->object);
    if (!in.image) in.pre = rs::HoldSkip::NoImage;
  }
  rs::registry_note_pending(rid, &in);
}

uint64_t now_ns() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

rs::TapContext tap_context() {
  rs::TapContext ctx;
  ctx.frame = current_frame();
  // HC6: the time is a line field only; with the hook log's lines off nothing reads it. (A context
  // taken before the log starts formats t_us 0 either way: its time precedes t0.)
  ctx.t_ns = rs::resource_log().wants_lines() ? now_ns() : 0;
  ctx.main_thread = std::this_thread::get_id() == g_main_thread;
  // VS5: the publish path's lines carry the publishing frame (hooks_set_log_frame).
  if (ctx.main_thread) {
    const uint64_t log_frame = g_log_frame.load(std::memory_order_relaxed);
    if (log_frame != 0) ctx.frame = log_frame;
  }
  return ctx;
}

rs::ResourceLog &resources() { test_arm_access(); return rs::resource_log(); }
bool log_active() { return resources().active() && !t_offmain_standby; }

// Q3 "Copy", steps 2-3: the GRT1 payload of `size` data bytes and its SHA-256, timed separately.
void build_payload(const std::string &meta, const uint8_t *data, int64_t size,
                   rs::PayloadCopy *copy, rs::PayloadPtr *bytes) {
  const uint64_t t0 = now_ns();
  auto payload = std::make_shared<rs::PayloadBytes>();
  rs::payload_header(meta, static_cast<uint64_t>(size), payload.get());
  payload->insert(payload->end(), data, data + size);
  const uint64_t t1 = now_ns();
  copy->hash = sha256_hex(payload->data(), payload->size());
  const uint64_t t2 = now_ns();
  copy->status = "ok";
  copy->payload_bytes = static_cast<int64_t>(payload->size());
  copy->copy_ns = static_cast<int64_t>(t1 - t0);
  copy->hash_ns = static_cast<int64_t>(t2 - t1);
  *bytes = std::move(payload);
}

// the payload of a host-decoded image. `copy` holds the source's
// facts; on success it becomes the decoded payload's (format, size), with `source_format` the
// format the host decoded from and `decode_ns` the seam's duplicate + decompress time. A decoded
// payload the policy still refuses (its format outside GRC_RESOURCE_FORMATS, or over
// GRC_RESOURCE_MAX_PAYLOAD_BYTES) keeps the source's facts, as the refusal it would otherwise be.
rs::PayloadCopy copy_decoded(rs::PayloadCopy copy, const rs::DecodeResult &decoded,
                             rs::PayloadPtr *bytes) {
  copy.decode_ns = decoded.decode_ns;
  if (decoded.format < 0 || decoded.format >= rs::kImageFormatCount ||
      !g_resource_policy.formats.permitted[decoded.format]) {
    copy.reason = "unsupported-format";
    return copy;
  }
  const int64_t expected = rs::expected_data_bytes(decoded.format, decoded.width, decoded.height,
                                                   decoded.mipmaps);
  if (expected < 0 || expected != decoded.data_size || decoded.data == nullptr) {
    copy.reason = "payload-unavailable";
    return copy;
  }
  const std::string meta =
      rs::payload_meta(rs::image_format_name(decoded.format), decoded.width, decoded.height,
                       decoded.mipmaps, decoded.data_size);
  if (rs::payload_size(meta, static_cast<uint64_t>(decoded.data_size)) >
      g_resource_policy.max_payload_bytes) {
    copy.reason = "payload-too-large";
    return copy;
  }
  build_payload(meta, decoded.data, decoded.data_size, &copy, bytes);
  copy.source_format = copy.format;
  copy.format = decoded.format;
  copy.width = decoded.width;
  copy.height = decoded.height;
  copy.mipmaps = decoded.mipmaps;
  copy.data_bytes = decoded.data_size;
  return copy;
}

// the hooked image as a GRT1 payload in its own format. Its
// hash is the cache's source key, and for a block source it is also the `block` variant.
struct SourcePayload {
  bool built = false;
  rs::PayloadCopy copy;  // hash, payload_bytes
  rs::PayloadPtr bytes;
  std::string format_name;
};

SourcePayload build_source_payload(int64_t source_format, int64_t width, int64_t height,
                                   bool mipmaps, int64_t source_bytes, const uint8_t *data) {
  SourcePayload out;
  const char *name = rs::image_format_name(source_format);
  if (name == nullptr || data == nullptr || source_bytes < 0) {
    return out;
  }
  out.format_name = name;
  const std::string meta = rs::payload_meta(name, width, height, mipmaps, source_bytes);
  build_payload(meta, data, source_bytes, &out.copy, &out.bytes);
  out.built = true;
  return out;
}

// Passthrough delivery (rs_texture_delivery.h): beside an ok host
// decode, the hooked block bytes as a GRT1 payload in their own block format, hashed here (the
// calling thread, or the worker that made the decode). `data` is the source image's own buffer,
// read only. Nothing happens unless a /9 stream runs a mode offering `block`, so every other
// stream's bytes are unchanged; a source whose size is not Godot's for its shape gets no variant
// (counted, never a wrong payload). G8kc: `prebuilt` is the same payload when the cache already
// built it for the source key.
void attach_block_variant(rs::PayloadCopy *copy, int64_t source_format, int64_t width,
                          int64_t height, bool mipmaps, int64_t source_bytes,
                          const uint8_t *data, const SourcePayload *prebuilt = nullptr) {
  if (!rs::texture_delivery_block_enabled() || copy->status != "ok" || copy->source_format < 0) {
    return;
  }
  const char *name = rs::image_format_name(source_format);
  const int64_t expected =
      name != nullptr ? rs::block_data_bytes(name, width, height, mipmaps) : -1;
  if (expected < 0 || expected != source_bytes || data == nullptr) {
    rs::texture_delivery_note_block(false, 0);
    return;
  }
  rs::PayloadCopy block;
  rs::PayloadPtr bytes;
  if (prebuilt != nullptr && prebuilt->built) {
    block = prebuilt->copy;
    bytes = prebuilt->bytes;
  } else {
    const std::string meta = rs::payload_meta(name, width, height, mipmaps, source_bytes);
    build_payload(meta, data, source_bytes, &block, &bytes);
  }
  copy->block_hash = block.hash;
  copy->block_format = name;
  copy->block_payload_bytes = block.payload_bytes;
  copy->block_bytes = std::move(bytes);
  rs::texture_delivery_note_block(true, static_cast<uint64_t>(block.payload_bytes));
}

// Derive beside the retained block variant, before coding the decoded base at rest.
void attach_opacity(rs::PayloadCopy *copy, const rs::PayloadPtr &base) {
  if (!rs::texture_opacity_enabled() || copy->block_hash.empty() || base == nullptr) return;
  const int stride = rs::payload_pixel_size(copy->format);
  // Only the engine's unorm8 decodes can prove exact alpha.
  if (copy->format != 5 && copy->format != 2 && copy->format != 3 && copy->format != 4) return;
  rs::TextureCache &cache = rs::texture_cache();
  const rs::CacheKey key{copy->block_hash, "opacity", "gom1/cell2"};
  rs::PageBytes map;
  std::string hash;
  if (cache.get(key, &map, &hash) != rs::CacheResult::Hit) {
    if (base->size() < 16) return;
    const auto *p = base->data();
    const std::size_t meta_len = std::uint32_t(p[8]) | (std::uint32_t(p[9]) << 8) |
        (std::uint32_t(p[10]) << 16) | (std::uint32_t(p[11]) << 24);
    const std::size_t offset = 16 + meta_len;
    if (offset > base->size()) return;
    const auto body = rs::encode_opacity(copy->width, copy->height, p + offset,
        base->size() - offset, stride, copy->format == 5 ? 3 : -1);
    if (body.empty()) return;
    map.assign(body.begin(), body.end());
    hash = sha256_hex(map.data(), map.size());
    cache.put(key, hash, map.data(), map.size(), "gom1");
  }
  copy->opacity_hash = hash;
  copy->opacity_payload_bytes = map.size();
  rs::PayloadPtr body = std::make_shared<rs::PayloadBytes>(std::move(map));
  rs::code_at_rest(&body);
  copy->opacity_bytes = std::move(body);
}

// the host decode through the persisted cache. The
// source key is the hash of the hooked image's own GRT1 payload; a verified file for (key,
// decoded, params) stands in for the engine's decompress, and a derived payload is stored. The
// cache is bypassed (outcome "uncached") while the perturb-decode sabotage is configured, so a
// warm cache can never hide it. With the cache off this is exactly texture_decode + copy_decoded.
constexpr const char *kDecodeParamsId = "engine-decompress/4.5.1";

rs::PayloadCopy derive_decoded(const rs::PayloadCopy &copy, rs::DecodeRequest request,
                               const uint8_t *src_data, rs::PayloadPtr *bytes, bool *handled,
                               SourcePayload *source) {
  *handled = false;
  rs::TextureCache &cache = rs::texture_cache();
  const bool cached = cache.enabled();
  std::string outcome = cached ? "uncached" : "";
  rs::CacheKey key;
  bool keyed = false;
  if (cached) {
    *source = build_source_payload(copy.format, copy.width, copy.height, copy.mipmaps,
                                   copy.data_bytes, src_data);
    if (source->built) {
      key.source = source->copy.hash;
      key.encoding = "decoded";
      key.params = kDecodeParamsId;
      keyed = !rs::texture_decode_perturb_active();
    }
  }
  if (keyed) {
    rs::PageBytes data;
    std::string hash;
    const rs::CacheResult result = cache.get(key, &data, &hash);
    outcome = result == rs::CacheResult::Hit ? "hit"
              : result == rs::CacheResult::Corrupt ? "corrupt" : "miss";
    if (result == rs::CacheResult::Hit) {
      // The same facts copy_decoded derives from a decode: the D8 table's format, the source's shape.
      const int64_t target = rs::decode_target_format(copy.format);
      const int64_t expected =
          target >= 0 ? rs::expected_data_bytes(target, copy.width, copy.height, copy.mipmaps) : -1;
      const std::string meta =
          expected >= 0 ? rs::payload_meta(rs::image_format_name(target), copy.width, copy.height,
                                           copy.mipmaps, expected)
                        : std::string();
      if (expected >= 0 && target < rs::kImageFormatCount &&
          g_resource_policy.formats.permitted[target] &&
          rs::payload_size(meta, static_cast<uint64_t>(expected)) == data.size()) {
        rs::PayloadCopy out = copy;
        out.status = "ok";
        out.decode_ns = 0;
        out.copy_ns = 0;
        out.hash_ns = 0;
        out.hash = hash;
        out.payload_bytes = static_cast<int64_t>(data.size());
        out.source_format = copy.format;
        out.format = target;
        out.data_bytes = expected;
        out.source_key = key.source;
        out.cache_outcome = "hit";
        *bytes = std::make_shared<rs::PayloadBytes>(std::move(data));
        *handled = true;
        return out;
      }
      outcome = "corrupt";  // a file that verifies but is not this decode's payload: derive again
    }
  }
  const rs::DecodeResult decoded = rs::texture_decode(request);
  if (!decoded.handled) {
    rs::PayloadCopy out = copy;
    out.decode_ns = decoded.decode_ns;
    return out;
  }
  *handled = true;
  rs::PayloadCopy out = copy_decoded(copy, decoded, bytes);
  out.source_key = source->built ? source->copy.hash : std::string();
  out.cache_outcome = outcome;
  if (keyed && out.status == "ok" && *bytes != nullptr && !decoded.perturbed) {
    cache.put(key, out.hash, (*bytes)->data(), (*bytes)->size(), "grt");
  }
  return out;
}

// G8kc: an ok payload that needs no derivation is its own source: its hash is the D7 key.
void note_source_payload(rs::PayloadCopy *copy) {
  if (copy->status == "ok" && rs::texture_cache().enabled()) {
    copy->source_key = copy->hash;
    copy->cache_outcome = "source";
  }
}

// --- The texture worker path (rs_texture_worker.h) -------
//
// The hook keeps every fact-based decision of copy_payload (status, reason, shape, payload size)
// and hands only the content -- copy, decode, hash -- to a worker, on a copy-on-write duplicate of
// the Image (Image::_duplicate shares the engine's bytes; the engine copies on its next write).

// The duplicate's Ref slot; dropping it releases the duplicate on whichever thread does so.
struct ImageDuplicate {
  void *slot = nullptr;
  void *object = nullptr;
  ~ImageDuplicate() {
    if (slot != nullptr && g_iface.ref_set_object != nullptr) {
      g_iface.ref_set_object(&slot, nullptr);
    }
  }
};

std::shared_ptr<ImageDuplicate> duplicate_image(void *image) {
  if (image == nullptr || g_image_binds.duplicate == nullptr ||
      g_iface.object_method_bind_ptrcall == nullptr || g_iface.ref_get_object == nullptr ||
      g_iface.ref_set_object == nullptr) {
    return nullptr;
  }
  auto dup = std::make_shared<ImageDuplicate>();
  const uint8_t deep = 0;  // GDExtensionBool: duplicate(false)
  const void *args[] = {&deep};
  g_iface.object_method_bind_ptrcall(g_image_binds.duplicate, image, args, &dup->slot);
  dup->object = g_iface.ref_get_object(&dup->slot);
  return dup->object != nullptr ? dup : nullptr;
}

// Whether this copy goes to a worker: N workers, a running pool, a payload of at least min_bytes.
bool worker_copy(int64_t data_bytes) {
  return g_texture_workers.load(std::memory_order_acquire) > 0 && data_bytes >= 0 &&
         static_cast<uint64_t>(data_bytes) >=
             g_texture_worker_min_bytes.load(std::memory_order_acquire) &&
         rs::texture_worker_pool().running();
}

// The worker side: exactly copy_payload's copy (or copy_decoded's decode) on the duplicate.
void run_texture_job(const rs::TextureJobPtr &job, std::shared_ptr<ImageDuplicate> dup,
                     rs::PayloadCopy base, bool decode, rs::DecodeRequest request,
                     const std::string &meta) {
  rs::PayloadPtr bytes;
  rs::PayloadCopy actual = base;
  if (decode) {
    request.image = dup->object;
    bool handled = false;
    SourcePayload source;
    const uint8_t *src_data = g_iface.image_ptr(dup->object);  // const: never a copy-on-write
    actual = derive_decoded(base, request, src_data, &bytes, &handled, &source);
    if (handled) {
      attach_block_variant(&actual, base.format, base.width, base.height, base.mipmaps,
                           base.data_bytes, src_data, &source);
      attach_opacity(&actual, bytes);
    } else {
      actual.reason = "unsupported-format";
    }
  } else {
    const uint8_t *data = g_iface.image_ptr(dup->object);  // const: never a copy-on-write
    if (data == nullptr) {
      actual.reason = "payload-unavailable";
    } else {
      build_payload(meta, data, base.data_bytes, &actual, &bytes);
      note_source_payload(&actual);
    }
  }
  dup.reset();  // the duplicate dies here, before the job is visible as done
  // TDR: the body's coding at rest is the job's last step, on this worker (rs_payload_rest.h).
  rs::code_at_rest(&bytes);
  rs::code_at_rest(&actual.block_bytes);
  job->finish(actual, std::move(bytes));
}

struct WarmTask : rs::WarmTaskBase {
  rs::TextureJobPtr job;
  std::shared_ptr<ImageDuplicate> dup;
  rs::PayloadCopy base;
  bool decode = false;
  rs::DecodeRequest request;
  std::string meta;

  void run() override {
    if (!claim_and_delay(rs::texture_worker_pool().delay_ms())) return;
    const uint64_t t0 = rs::warm_now_ns();
    run_texture_job(job, std::move(dup), base, decode, request, meta);
    const uint64_t t1 = rs::warm_now_ns();
    rs::warm_counters().note_done(t1, t1 - t0, job->mispredict());
  }
  void drop_source() override { dup.reset(); }
};

// Hands `predicted`'s content to a worker. False (nothing submitted) when the duplicate or the
// pool is unavailable: the caller then copies synchronously.
bool submit_texture_job(rs::PayloadCopy *predicted, const rs::PayloadCopy &base, const Ref *image,
                        bool decode, const rs::DecodeRequest &request, const std::string &meta,
                        rs::TextureJobPtr *job_out,
                        std::shared_ptr<rs::WarmTaskBase> *warm = nullptr) {
  const uint64_t t0 = now_ns();
  std::shared_ptr<ImageDuplicate> dup = duplicate_image(image->object);
  const uint64_t t1 = now_ns();
  if (dup == nullptr) {
    return false;
  }
  auto job = std::make_shared<rs::TextureJob>(*predicted);
  if (warm != nullptr) {
    auto task = std::make_shared<WarmTask>();
    task->job = job;
    task->dup = std::move(dup);
    task->base = base;
    task->decode = decode;
    task->request = request;
    task->meta = meta;
    if (!rs::texture_worker_pool().submit([task] { task->run(); }, false)) {
      return false;
    }
    *warm = std::move(task);
  } else if (!rs::texture_worker_pool().submit([job, dup, base, decode, request, meta]() mutable {
               run_texture_job(job, std::move(dup), base, decode, request, meta);
             })) {
    return false;
  }
  predicted->worker = true;
  predicted->dup_ns = static_cast<int64_t>(t1 - t0);
  *job_out = std::move(job);
  return true;
}

// Q3 "Copy", steps 1-3. Nothing is copied for an unreadable Image, a format
// outside GRC_RESOURCE_FORMATS or a payload over GRC_RESOURCE_MAX_PAYLOAD_BYTES.
// The GRT1 bytes go to `bytes` (G2b2: the texture mirror keeps them); null
// unless the copy is "ok". G8kw: under GRC_TEXTURE_WORKERS=<N> an "ok" copy may instead be a
// prediction whose content `*job` delivers (`bytes` then stays null).
rs::PayloadCopy copy_payload_identity(const ImageFacts &facts, const Ref *image,
                                      rs::PayloadPtr *bytes, rs::TextureJobPtr *job,
                                      std::shared_ptr<rs::WarmTaskBase> *warm = nullptr) {
  bytes->reset();
  job->reset();
  rs::PayloadCopy copy;
  copy.format = facts.format;
  copy.width = facts.width;
  copy.height = facts.height;
  copy.mipmaps_known = facts.mipmaps_known;
  copy.mipmaps = facts.mipmaps;
  copy.data_bytes = facts.data_size;
  if (!facts.ok || !facts.mipmaps_known || !g_image_binds.payload_available) {
    copy.reason = "payload-unavailable";
    return copy;
  }
  if (!rs::format_permitted(g_resource_policy.formats, facts.format, facts.height)) {
    if (rs::texture_decode_enabled() && facts.format >= 0 && facts.format < rs::kImageFormatCount) {
      // under GRC_TEXTURE_DECODE=engine the host-decode seam
      // (rs_texture_decode.cpp) turns a block-compressed image into an RGBA8/R8/RG8 payload with
      // the engine's own Image::decompress, on a duplicate; it declines everything else.
      const int64_t target = rs::decode_target_format(facts.format);
      if (target >= 0 && (target >= rs::kImageFormatCount ||
                          !g_resource_policy.formats.permitted[target])) {
        // G8f: a decode whose payload the policy would refuse is not run. BC6H and ASTC HDR
        // decode to half floats (RGBH, RGBAH), which only a GRC_RESOURCE_FORMATS naming them
        // admits; without that the texture keeps G8t's typed refusal and costs nothing.
        copy.reason = "unsupported-format";
        return copy;
      }
      rs::DecodeRequest request;
      request.format = facts.format;
      request.width = static_cast<int32_t>(facts.width);
      request.height = static_cast<int32_t>(facts.height);
      request.mipmaps = facts.mipmaps;
      request.image = image->object;
      request.frame = current_frame();
      if (target >= 0 && g_texture_workers.load(std::memory_order_acquire) > 0) {
        // The decode's outcome predicted from the decode table, its content left to a worker. A
        // decoded payload the policy would refuse stays synchronous (the refusal keeps the
        // source's facts and a measured decode_ns, as before).
        const int64_t expected =
            rs::expected_data_bytes(target, facts.width, facts.height, facts.mipmaps);
        const std::string meta =
            expected >= 0 ? rs::payload_meta(rs::image_format_name(target), facts.width,
                                             facts.height, facts.mipmaps, expected)
                          : std::string();
        if (expected >= 0 && target < rs::kImageFormatCount &&
            g_resource_policy.formats.permitted[target] &&
            rs::payload_size(meta, static_cast<uint64_t>(expected)) <=
                g_resource_policy.max_payload_bytes &&
            worker_copy(expected)) {
          rs::PayloadCopy predicted = copy;
          predicted.source_format = copy.format;
          predicted.format = target;
          predicted.data_bytes = expected;
          predicted.status = "ok";
          predicted.payload_bytes =
              static_cast<int64_t>(rs::payload_size(meta, static_cast<uint64_t>(expected)));
          if (submit_texture_job(&predicted, copy, image, true, request, meta, job, warm)) {
            return predicted;
          }
        }
      }
      bool handled = false;
      SourcePayload source;
      const uint8_t *src_data = g_iface.image_ptr(image->object);
      rs::PayloadCopy out = derive_decoded(copy, request, src_data, bytes, &handled, &source);
      if (handled) {
        attach_block_variant(&out, facts.format, facts.width, facts.height, facts.mipmaps,
                             facts.data_size, src_data, &source);
        attach_opacity(&out, *bytes);
        return out;
      }
      copy.decode_ns = out.decode_ns;  // the cost of a decode that was tried and refused
    }
    copy.reason = "unsupported-format";
    return copy;
  }
  const int64_t expected =
      rs::expected_data_bytes(facts.format, facts.width, facts.height, facts.mipmaps);
  if (expected < 0 || expected != facts.data_size) {
    // The Image does not hold the bytes its shape implies: nothing safe to copy.
    copy.reason = "payload-unavailable";
    return copy;
  }
  const std::string meta = rs::payload_meta(rs::image_format_name(facts.format), facts.width,
                                            facts.height, facts.mipmaps, facts.data_size);
  if (rs::payload_size(meta, static_cast<uint64_t>(facts.data_size)) >
      g_resource_policy.max_payload_bytes) {
    copy.reason = "payload-too-large";
    return copy;
  }
  if (worker_copy(facts.data_size)) {
    // G8kw: the shape and size are final here; only the bytes and their hash are the worker's.
    rs::PayloadCopy predicted = copy;
    predicted.status = "ok";
    predicted.payload_bytes =
        static_cast<int64_t>(rs::payload_size(meta, static_cast<uint64_t>(facts.data_size)));
    if (submit_texture_job(&predicted, copy, image, false, rs::DecodeRequest(), meta, job, warm)) {
      return predicted;
    }
  }
  const uint8_t *data = g_iface.image_ptr(image->object);
  if (data == nullptr) {
    copy.reason = "payload-unavailable";
    return copy;
  }
  build_payload(meta, data, facts.data_size, &copy, bytes);
  note_source_payload(&copy);
  return copy;
}

// copy_payload_identity, then (TDR) the synchronous body's coding at rest on this same thread, as
// a worker's job ends with it: under GRC_TEXTURE_WORKERS=sync the hook is the worker. A worker's
// prediction carries no bytes yet; its job codes them (run_texture_job). The create and update
// hooks call copy_payload_identity and code after forwarding the call instead.
rs::PayloadCopy copy_payload(const ImageFacts &facts, const Ref *image, rs::PayloadPtr *bytes,
                             rs::TextureJobPtr *job,
                             std::shared_ptr<rs::WarmTaskBase> *warm = nullptr) {
  rs::PayloadCopy copy = copy_payload_identity(facts, image, bytes, job, warm);
  rs::code_at_rest(bytes);
  rs::code_at_rest(&copy.block_bytes);
  return copy;
}

// Whether the omit-op sabotage drops this texture call. The hook then leaves it
// out of the mirror and of the hook log's registry alike (the log still writes
// the line, marked omitted), so the two stay in agreement and the sabotage
// shows as pixels, not as texture-log-divergence.
bool omitted(const char *op) { return streaming() && mirror().omits(op, current_frame()); }

// The mirror and the hook log assign texture ids independently, each under its own lock, from
// the same sequence of identity calls. Loader threads create textures too, so
// every texture identity tap holds this lock across both calls: the two see the calls in one
// order and assign the same ids (`texture-versions-current` compares them).
// Writes retain their identity ordering; lifetime is protected by OffmainGuard, which also
// covers adoption reads before this lock is taken. Main never waits on this lock at Release.
std::mutex g_texture_order;
// LS3 test-only (GRC_TEST_INFLIGHT_DELAY_MS): an off-main texture create sleeps this long between
// its streaming() re-check and its mirror write, so a disarm deterministically meets a write in
// flight. 0 (the default): one relaxed load on that path only.
std::atomic<uint32_t> g_test_inflight_delay_ms{0};
std::atomic<uint32_t> g_test_materialize_delay_ms{0};
// Only the delay probe uses this gate. A skipped wait must be observable without dereferencing
// an arm that the negative test deliberately released. The release generation is per load.
std::mutex g_test_reader_mutex;
uint64_t g_test_released_generation = 0;
#if SCENEWIRE_DEV_PATHS
std::map<uint64_t, uint64_t> g_test_readers_after_release;

void test_reader_evidence() {  // g_test_reader_mutex held
  JsonWriter json;
  json.object_begin();
  uint64_t total = 0;
  for (const auto &entry : g_test_readers_after_release) total += entry.second;
  json.field("reader_after_release", static_cast<int64_t>(total));
  json.key("arms").array_begin();
  for (const auto &entry : g_test_readers_after_release) {
    json.object_begin();
    json.field("arm_index", static_cast<int64_t>(entry.first));
    json.field("reader_after_release", static_cast<int64_t>(entry.second));
    json.object_end();
  }
  json.array_end();
  json.object_end();
  const char *dir = grc::rs::env("GRC_EVIDENCE_DIR");
  if (dir != nullptr) write_file(path_join(dir, "reader-after-release.json"), json.take());
}

#endif
bool test_reader_delay(uint32_t ms, std::unique_lock<std::mutex> *guard) {
  if (ms == 0) return true;
  *guard = std::unique_lock<std::mutex>(g_test_reader_mutex);
  const uint64_t admitted_generation = g_test_released_generation;
#if SCENEWIRE_DEV_PATHS
  const char *dir = grc::rs::env("GRC_EVIDENCE_DIR");
  if (dir != nullptr) write_file(path_join(dir, "reader-delay-arm-" +
      std::to_string(admitted_generation + 1) + ".json"), "{\"pending\":true}");
#endif
  guard->unlock();
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  guard->lock();
  if (admitted_generation == g_test_released_generation) return true;
#if SCENEWIRE_DEV_PATHS
  ++g_test_readers_after_release[admitted_generation + 1];
  test_reader_evidence();
#endif
  return false;
}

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
  // HC3: where vertex_data starts in the surface's GRM1 payload (magic, meta length, meta and the
  // 40-byte geometry block before it), so a region update names its bytes in the mirror's copy.
  size_t payload_data_offset = 0;
};

std::map<uint64_t, std::vector<MeshSurfaceBuffer>> g_mesh_buffers;  // guarded by g_mutex
// region updates the hook re-encoded and re-hashed for its own log
// line (only while resources.jsonl is open; counters.json mesh_region_rehashes).
std::atomic<uint64_t> g_mesh_region_rehashes{0};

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

SurfaceView surface_view(const SurfaceDataPrefix &sd) {
  SurfaceView v;
  v.primitive = sd.primitive;
  v.format = sd.format;
  v.vertex_count = sd.vertex_count;
  v.index_count = sd.index_count;
  v.aabb = sd.aabb;
  v.uv_scale = sd.uv_scale;
  v.vertex = sd.vertex_data.ptr();
  v.vertex_bytes = static_cast<size_t>(sd.vertex_data.size());
  v.attribute = sd.attribute_data.ptr();
  v.attribute_bytes = static_cast<size_t>(sd.attribute_data.size());
  v.skin = sd.skin_data.ptr();
  v.skin_bytes = static_cast<size_t>(sd.skin_data.size());
  v.index = sd.index_data.ptr();
  v.index_bytes = static_cast<size_t>(sd.index_data.size());
  v.blend_shape_bytes = sd.blend_shape_data.size();
  return v;
}

void assign_bytes(std::vector<uint8_t> *out, const uint8_t *data, size_t size) {
  if (data == nullptr || size == 0) {
    out->clear();
    return;
  }
  out->assign(data, data + size);
}

rs::MeshSurfaceCopy copy_mesh_surface(const SurfaceView &sd, MeshSurfaceBuffer *buffer,
                                      rs::PayloadPtr *payload_out) {
  rs::MeshSurfaceCopy copy;
  copy.primitive = sd.primitive;
  copy.format = sd.format;
  copy.vertex_count = sd.vertex_count;
  copy.index_count = sd.index_count;

  rs::SurfaceFacts facts;
  facts.primitive = sd.primitive;
  facts.format = sd.format;
  facts.vertex_data_bytes = static_cast<int64_t>(sd.vertex_bytes);
  facts.attribute_data_bytes = static_cast<int64_t>(sd.attribute_bytes);
  facts.skin_data_bytes = static_cast<int64_t>(sd.skin_bytes);
  facts.index_data_bytes = static_cast<int64_t>(sd.index_bytes);
  facts.vertex_count = sd.vertex_count;
  facts.index_count = sd.index_count;
  facts.blend_shape_data_bytes = sd.blend_shape_bytes;
  const rs::SurfaceClassification classification = rs::classify_surface(facts);

  buffer->ok = false;
  buffer->primitive = sd.primitive;
  buffer->format = sd.format;
  buffer->vertex_count = sd.vertex_count;
  buffer->index_count = sd.index_count;
  buffer->aabb = sd.aabb;
  buffer->uv_scale = sd.uv_scale;
  buffer->vertex_data.clear();
  buffer->attribute_data.clear();
  buffer->skin_data.clear();
  buffer->index_data.clear();
  payload_out->reset();
  if (!classification.ok) {
    copy.status = "unsupported";
    copy.reason = classification.reason;
    return copy;
  }

  const std::string meta = rs::payload_meta(
      sd.primitive, sd.format, sd.vertex_count, sd.index_count,
      static_cast<int64_t>(sd.vertex_bytes), static_cast<int64_t>(sd.attribute_bytes),
      static_cast<int64_t>(sd.skin_bytes), static_cast<int64_t>(sd.index_bytes));
  const uint64_t data_bytes = static_cast<uint64_t>(sd.vertex_bytes) +
                              static_cast<uint64_t>(sd.attribute_bytes) +
                              static_cast<uint64_t>(sd.skin_bytes) +
                              static_cast<uint64_t>(sd.index_bytes);
  if (rs::mesh_payload_size(meta, data_bytes) > g_resource_policy.max_payload_bytes) {
    copy.status = "unsupported";
    copy.reason = "payload-too-large";
    return copy;
  }
  buffer->payload_data_offset = static_cast<size_t>(rs::mesh_payload_size(meta, 0));

  const uint64_t t0 = now_ns();
  assign_bytes(&buffer->vertex_data, sd.vertex, sd.vertex_bytes);
  assign_bytes(&buffer->attribute_data, sd.attribute, sd.attribute_bytes);
  assign_bytes(&buffer->skin_data, sd.skin, sd.skin_bytes);
  assign_bytes(&buffer->index_data, sd.index, sd.index_bytes);
  auto payload = std::make_shared<rs::PayloadBytes>(rs::encode_payload(
      sd.primitive, sd.format, sd.vertex_count, sd.index_count, sd.aabb, sd.uv_scale,
      buffer->vertex_data.data(), buffer->vertex_data.size(), buffer->attribute_data.data(),
      buffer->attribute_data.size(), buffer->skin_data.data(), buffer->skin_data.size(),
      buffer->index_data.data(), buffer->index_data.size()));
  const uint64_t t1 = now_ns();
  copy.hash = sha256_hex(payload->data(), payload->size());
  const uint64_t t2 = now_ns();
  copy.status = "ok";
  copy.copy_ns = static_cast<int64_t>(t1 - t0);
  copy.hash_ns = static_cast<int64_t>(t2 - t1);
  buffer->ok = true;
  *payload_out = std::move(payload);
  return copy;
}

rs::MeshSurfaceCopy copy_mesh_surface(const SurfaceDataPrefix &sd, MeshSurfaceBuffer *buffer,
                                      rs::PayloadPtr *payload_out) {
  return copy_mesh_surface(surface_view(sd), buffer, payload_out);
}

// Re-encodes and re-hashes a surface already in `buffer` (whole payload, D6): used after a region
// update is applied in place. `buffer.ok` must already be true (a refused surface is never
// re-hashed; its region updates are "version + 1 only"). The new payload goes to `payload_out`
// (G5e: the mirror's new surface version).
rs::MeshSurfaceCopy rehash_mesh_surface(const MeshSurfaceBuffer &buffer,
                                        rs::PayloadPtr *payload_out) {
  rs::MeshSurfaceCopy copy;
  copy.primitive = buffer.primitive;
  copy.format = buffer.format;
  copy.vertex_count = buffer.vertex_count;
  copy.index_count = buffer.index_count;
  const uint64_t t0 = now_ns();
  auto payload = std::make_shared<rs::PayloadBytes>(rs::encode_payload(
      buffer.primitive, buffer.format, buffer.vertex_count, buffer.index_count, buffer.aabb,
      buffer.uv_scale, buffer.vertex_data.data(), buffer.vertex_data.size(),
      buffer.attribute_data.data(), buffer.attribute_data.size(), buffer.skin_data.data(),
      buffer.skin_data.size(), buffer.index_data.data(), buffer.index_data.size()));
  const uint64_t t1 = now_ns();
  copy.hash = sha256_hex(payload->data(), payload->size());
  const uint64_t t2 = now_ns();
  copy.status = "ok";
  copy.copy_ns = static_cast<int64_t>(t1 - t0);
  copy.hash_ns = static_cast<int64_t>(t2 - t1);
  *payload_out = std::move(payload);
  return copy;
}

// --- shader code and material parameter decode at the hook
// -----------------------------
//
// shader_create_from_code and shader_set_code copy the code as UTF-8, build the render-stream-
// shader/1 (GRP1) payload and hash it, exactly as copy_payload does for a texture's Image bytes
// and copy_mesh_surface does for a mesh surface. A D11 reason (TIME, screen texture, SDF, global
// uniform, a shader_type other than canvas_item) makes the shader `unsupported`; the D7
// CanvasItemMaterial recognizer runs regardless (a recognized engine-generated shader is never
// refused by D11, Q1e). `copy_ns` covers the UTF-8 decode and the payload encode, `scan_ns` the
// token scan and the template comparison, `hash_ns` the SHA-256 alone.
rs::ShaderCopy copy_shader_code_text(const std::string &code, uint64_t t0,
                                     rs::PayloadPtr *payload_out = nullptr) {
  rs::ShaderCopy copy;
  copy.code_bytes = static_cast<int64_t>(code.size());
  const uint64_t t_decode = now_ns();
  const rs::ShaderScan scan =
      rs::scan_shader_code(code, g_shader_time_carried.load(std::memory_order_relaxed));
  const rs::CanvasItemMaterialBuiltin builtin = rs::recognize_canvas_item_material(code);
  const uint64_t t_scan = now_ns();
  copy.mode = scan.mode;
  copy.uses = scan.uses;
  copy.builtin = builtin.recognized;
  copy.builtin_blend_mode = builtin.blend_mode;
  copy.builtin_light_mode = builtin.light_mode;
  copy.builtin_particles_animation = builtin.particles_animation;
  copy.scan_ns = static_cast<int64_t>(t_scan - t_decode);
  if (!scan.reason.empty()) {
    copy.status = "unsupported";
    copy.reason = scan.reason;
  } else {
    copy.status = "ok";
  }
  const std::string meta = rs::payload_meta(static_cast<uint64_t>(code.size()));
  if (rs::shader_payload_size(meta, static_cast<uint64_t>(code.size())) >
      g_resource_policy.max_payload_bytes) {
    copy.status = "unsupported";
    copy.reason = "payload-too-large";
    copy.copy_ns = static_cast<int64_t>(t_decode - t0);
    return copy;
  }
  auto payload = std::make_shared<rs::PayloadBytes>(rs::encode_payload(code));
  const uint64_t t_encode = now_ns();
  copy.hash = sha256_hex(payload->data(), payload->size());
  const uint64_t t_hash = now_ns();
  copy.payload_bytes = static_cast<int64_t>(payload->size());
  copy.copy_ns = static_cast<int64_t>((t_decode - t0) + (t_encode - t_scan));
  copy.hash_ns = static_cast<int64_t>(t_hash - t_encode);
  if (payload_out != nullptr) {
    *payload_out = std::move(payload);  // G55d: the mirror's shader table shares these bytes
  }
  return copy;
}

rs::ShaderCopy copy_shader_code(const void *code_ptr, rs::PayloadPtr *payload_out = nullptr) {
  const uint64_t t0 = now_ns();
  return copy_shader_code_text(rs::decode_string(code_ptr), t0, payload_out);
}

// the capture's own temporary objects. While a thread is inside
// hooks_internal_begin/end, shader_create_from_code hands the code it receives to the caller
// (rs_adopt.cpp's temporary Shader) and returns a real empty shader without compiling it,
// instead of sending the code to the server, mirror or hook log. Every other
// shader and free call passes straight to the engine: none of them is the game's.
thread_local bool t_internal = false;
// Capture is dlopen'd: avoid __tls_get_addr per hook using a few bytes of glibc's static TLS surplus.
thread_local bool t_offmain_standby GRC_INITIAL_EXEC_TLS = false;
thread_local bool t_reload_scope GRC_INITIAL_EXEC_TLS = false;
// Only the main thread inside the reload scope reads or writes these temporary RIDs.
uint64_t g_reload_temps[4] = {};
std::size_t g_reload_temp_count = 0;
uint64_t g_reload_creates = 0;
uint64_t g_reload_frees = 0;
uint64_t g_reload_extra = 0;
thread_local unsigned t_test_counted_depth GRC_INITIAL_EXEC_TLS = 0;
std::atomic<uint64_t> g_test_uncounted_accesses{0};
std::atomic<uint64_t> g_test_held_free{0};
std::atomic<uint32_t> g_test_admission_delay_ms{0};
bool g_test_standby_view_off = false;
bool g_test_hot_view_off = false;
bool g_test_admission_probe = false;

void test_arm_access() {
  // Only the admission probe reads the test counter/TLS depth. Standby flag queries are safe;
  // a TLS-denied invocation never proceeds to the active arm's mirror or log.
  if (g_test_admission_delay_ms.load(std::memory_order_relaxed) != 0 &&
      std::this_thread::get_id() != g_main_thread && !t_offmain_standby &&
      t_test_counted_depth == 0 && (rs::mirror_enabled() || rs::resource_log().active())) {
    g_test_uncounted_accesses.fetch_add(1, std::memory_order_relaxed);
  }
}
std::atomic<std::uint64_t> g_internal_any{0};
// The common path avoids dynamic-library TLS lookup. A thread increments before setting its
// flag and decrements after clearing it, so its own internal calls always see a nonzero count.
// Calls on other threads retain their old per-thread decision. No lock or TLS-model change.
bool internal_work() {
  return g_internal_any.load(std::memory_order_relaxed) != 0 && t_internal;
}
bool reload_work() {
  return g_internal_any.load(std::memory_order_relaxed) != 0 && t_reload_scope;
}

// Call only after checking t_reload_scope: the temporary set belongs to the main thread.
bool reload_temp(uint64_t rid) {
  for (std::size_t i = 0; i < g_reload_temp_count; ++i) {
    if (g_reload_temps[i] == rid) return true;
  }
  return false;
}

thread_local std::string *t_internal_code = nullptr;
thread_local uint64_t *t_internal_rid = nullptr;

// PM7: the plain-Array material parameters the hooks saw (counters.json captured.array_params):
// per parameter name, per "<element types> x<size> -> <packed form or param-type>", the calls.
std::mutex g_array_params_mutex;
std::map<std::string, std::map<std::string, uint64_t>> g_array_params;
void note_array_param(const std::string &name, const rs::DecodedParam &d) {
  const std::string key = (d.array_elements.empty() ? std::string("empty") : d.array_elements) +
                          " x" + std::to_string(d.array_n) + " -> " +
                          (d.array_form ? d.array_type : std::string("param-type"));
  std::lock_guard<std::mutex> lock(g_array_params_mutex);
  ++g_array_params[name][key];
}

// A material or instance parameter's Variant value (D8), classified applied/rejected/unknown
// (D6) for the hook log; the decoded name and value never reach counters.json (Q2).
rs::MaterialParamCopy decode_material_param(const void *value_ptr,
                                            rs::DecodedParam *decoded_out = nullptr) {
  const uint64_t t0 = now_ns();
  rs::DecodedParam decoded = rs::decode_variant(value_ptr);
  const uint64_t t1 = now_ns();
  rs::MaterialParamCopy copy;
  copy.type = decoded.type;
  copy.n = decoded.n;
  copy.decode_ns = static_cast<int64_t>(t1 - t0);
  if (decoded.status == "ok") {
    copy.outcome = "applied";
  } else if (decoded.type == "object") {
    copy.outcome = "rejected";
  } else {
    copy.outcome = "unknown";
  }
  if (decoded_out != nullptr) {
    *decoded_out = std::move(decoded);  // G55d: the mirror keeps the value itself
  }
  return copy;
}

// --- gate -1 hooks -----------------------------------------------------------

void hook_add_rect(void *self, RID item, const Rect2 *rect, const Color *color, bool antialiased) {
  OffmainGuard inflight;

  bump(kAddRect);
  if (g_validation_logs && rect != nullptr && color != nullptr) {
    RectCapture capture = {item.id, *rect, *color, antialiased};
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_rects.size() < kMaxRects) {
      bool seen = false;
      for (const RectCapture &existing : g_rects) {
        if (same_rect_capture(existing, capture)) {
          seen = true;
          break;
        }
      }
      if (!seen) {
        g_rects.push_back(capture);
      }
    }
  }
  if (streaming() && rect != nullptr && color != nullptr) {
    mirror().add_rect(item.id, to_rect(*rect), to_color(*color), antialiased, current_frame());
  }
  original<FnAddRect>(kAddRect)(self, item, rect, color, antialiased);
}

void hook_add_texture_rect(void *self, RID item, const Rect2 *rect, RID texture, bool tile,
                           const Color *modulate, bool transpose) {
  OffmainGuard inflight;

  bump(kAddTextureRect);
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  if (streaming() && rect != nullptr && modulate != nullptr) {
    // A mirror tap: the raw arguments, flips included.
    mirror().add_texture_rect(item.id, to_rect(*rect), texture.id, tile, to_color(*modulate),
                              transpose, current_frame());
  }
  if (rect != nullptr && modulate != nullptr) {
    // Full capture: the raw arguments,
    // negative sizes (flips) included.
    TextureRectKey key;
    zero(&key);
    key.item = item.id;
    key.rect = *rect;
    key.texture = texture.id;
    key.modulate = *modulate;
    key.tile = tile;
    key.transpose = transpose;
    log_entry(&g_texture_rects, pod(key));
  }
  original<FnAddTextureRect>(kAddTextureRect)(self, item, rect, texture, tile, modulate,
                                              transpose);
}

void hook_add_texture_rect_region(void *self, RID item, const Rect2 *rect, RID texture,
                                  const Rect2 *source, const Color *modulate, bool transpose,
                                  bool clip_uv) {
  OffmainGuard inflight;

  bump(kAddTextureRectRegion);
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  if (streaming() && rect != nullptr && source != nullptr && modulate != nullptr) {
    mirror().add_texture_rect_region(item.id, to_rect(*rect), texture.id, to_rect(*source),
                                     to_color(*modulate), transpose, clip_uv, current_frame());
  }
  if (rect != nullptr && source != nullptr && modulate != nullptr) {
    TextureRectRegionKey key;
    zero(&key);
    key.item = item.id;
    key.rect = *rect;
    key.texture = texture.id;
    key.source = *source;
    key.modulate = *modulate;
    key.transpose = transpose;
    key.clip_uv = clip_uv;
    log_entry(&g_texture_rect_regions, pod(key));
  }
  original<FnAddTextureRectRegion>(kAddTextureRectRegion)(self, item, rect, texture, source,
                                                          modulate, transpose, clip_uv);
}

void hook_add_msdf_texture_rect_region(void *self, RID item, const Rect2 *rect, RID texture,
                                       const Rect2 *source, const Color *modulate,
                                       int outline_size, float px_range, float scale) {
  OffmainGuard inflight;

  bump(kAddMsdfTextureRectRegion);
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  // the /3 command, no longer a typed refusal.
  if (streaming() && rect != nullptr && source != nullptr && modulate != nullptr) {
    mirror().add_msdf_texture_rect_region(item.id, to_rect(*rect), texture.id, to_rect(*source),
                                          to_color(*modulate), outline_size, px_range, scale,
                                          current_frame());
  }
  if (rect != nullptr && source != nullptr && modulate != nullptr) {
    MsdfRectKey key;
    zero(&key);
    key.item = item.id;
    key.rect = *rect;
    key.texture = texture.id;
    key.source = *source;
    key.modulate = *modulate;
    key.outline_size = outline_size;
    key.px_range = px_range;
    key.scale = scale;
    log_entry(&g_msdf_rects, pod(key));
  }
  original<FnAddMsdfTextureRectRegion>(kAddMsdfTextureRectRegion)(
      self, item, rect, texture, source, modulate, outline_size, px_range, scale);
}

void hook_add_polygon(void *self, RID item, const Vector<Point2> *points,
                      const Vector<Color> *colors, const Vector<Point2> *uvs, RID texture) {
  OffmainGuard inflight;

  bump(kAddPolygon);
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  if (streaming()) {
    mirror().add_primitive(item.id, whole_points(points), whole_colors(colors), whole_points(uvs),
                           texture.id, /*polygon=*/true, current_frame());
  }
  if (g_validation_logs) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_polygons.size() < kMaxPolygons) {
      PolygonCapture capture;
      capture.item = item.id;
      capture.texture = texture.id;
      capture.points_total = points != nullptr ? points->size() : 0;
      capture.colors_total = colors != nullptr ? colors->size() : 0;
      capture.uvs_count = uvs != nullptr ? uvs->size() : 0;
      const int64_t point_limit = capture.points_total < static_cast<int64_t>(kMaxPolygonPoints)
                                      ? capture.points_total
                                      : static_cast<int64_t>(kMaxPolygonPoints);
      for (int64_t i = 0; i < point_limit; ++i) {
        capture.points.push_back(points->ptr()[i]);
      }
      const int64_t color_limit = capture.colors_total < static_cast<int64_t>(kMaxPolygonPoints)
                                      ? capture.colors_total
                                      : static_cast<int64_t>(kMaxPolygonPoints);
      for (int64_t i = 0; i < color_limit; ++i) {
        capture.colors.push_back(colors->ptr()[i]);
      }
      g_polygons.push_back(capture);
    }
  }
  original<FnAddPolygon>(kAddPolygon)(self, item, points, colors, uvs, texture);
}

// --- texture_set_path ----------------------------------
//
// The engine calls texture_set_path(rid, "res://...") right after texture_2d_create on the loading
// thread (compressed_texture.cpp:91-96, :158-161), so the path of a texture is known to the hook.
// The registry holds the engine String without decoding it on the loading thread. Under
// GRC_TEXTURE_CACHE_DIR the arm also records decoded calls for texture-cache.json and
// counters.json `captured.texture_set_path`.

struct CacheNote {
  rs::PayloadCopy copy;
  rs::TextureJobPtr job;
};

std::mutex g_cache_mutex;
std::map<uint64_t, CacheNote> g_cache_notes;
std::vector<std::pair<uint64_t, std::string>> g_set_path_calls;

// Keeps only the small facts the evidence needs: the payload bytes (the block variant's, the
// worker job's) must not stay alive for the session through this registry.
void slim_note(CacheNote *note) {
  note->copy.block_bytes.reset();
  note->copy.opacity_bytes.reset();
}

// Resolves a finished job into its note (source key, outcome, status, hash) and drops the job, and
// with it the payload bytes the job holds. Under g_cache_mutex.
void resolve_note(CacheNote *note) {
  if (note->job != nullptr && note->job->done()) {
    note->job->fill(&note->copy);
    note->copy.status = note->job->actual().status;
    note->job.reset();
    slim_note(note);
  }
}

std::vector<uint64_t> g_cache_pending;  // ids whose job was not done when last looked at

void note_cache_texture(uint64_t id, const rs::PayloadCopy &copy, const rs::TextureJobPtr &job) {
  if (!rs::texture_cache().enabled()) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_cache_mutex);
  // Sweep the jobs that finished since the last texture, so a long session holds none of them.
  std::vector<uint64_t> still;
  for (uint64_t pending : g_cache_pending) {
    auto it = g_cache_notes.find(pending);
    if (it == g_cache_notes.end()) continue;
    resolve_note(&it->second);
    if (it->second.job != nullptr) still.push_back(pending);
  }
  g_cache_pending.swap(still);
  if (g_cache_notes.size() < kMaxTextures) {
    CacheNote note{copy, job};
    slim_note(&note);
    resolve_note(&note);
    if (note.job != nullptr) g_cache_pending.push_back(id);
    g_cache_notes[id] = std::move(note);
  }
}

// The hook records paths in the registry in standby too. Decoded evidence notes are kept only
// under GRC_TEXTURE_CACHE_DIR.
bool g_path_hook_records = false;

void hook_texture_set_path(void *self, RID texture, const void *path) {
  OffmainGuard inflight;

  if (reload_work() && reload_temp(texture.id)) {
    original<FnTextureSetPath>(kTextureSetPath)(self, texture, path);
    return;
  }
  bump(kTextureSetPath);
  if (rs::registry_on()) {
    rs::registry_note_texture_path(texture.id, registry_held_string(path));
  }
  // The always mode queues fresh .ctex RIDs for release at the frame boundary.
  // Other modes pay only one relaxed load; the cache shares the decoded path when needed.
  const bool evict = (rs::texture_release_flags() & rs::kReleaseEvict) != 0;
  std::string text;
  if (evict || g_path_hook_records) text = rs::decode_string(path);
  if (evict && rs::evict_path_is_ctex(text)) rs::evict_queue().note(texture.id, current_frame());
  if (g_path_hook_records) {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    if (!inflight.standby() && g_set_path_calls.size() < kMaxTextures) {
      g_set_path_calls.emplace_back(texture.id, text);
    }
  }
  original<FnTextureSetPath>(kTextureSetPath)(self, texture, path);
}

RID hook_texture_2d_create(void *self, const Ref *image) {
  OffmainGuard inflight(true, "texture-create");

  if (reload_work()) {
    const RID result = original<FnTexture2dCreate>(kTexture2dCreate)(self, image);
    if (g_reload_temp_count < 4) {
      g_reload_temps[g_reload_temp_count++] = result.id;
    } else {
      ++g_reload_extra;
    }
    ++g_reload_creates;
    return result;
  }
  bump(kTexture2dCreate);
  const uint64_t t_hook = now_ns();
  // D3: the bytes are copied and hashed here, on the calling thread, before the
  // engine sees the call (a worker-thread create is initialized later, from
  // whatever the Image then holds). G8kw: or, under GRC_TEXTURE_WORKERS=<N>, a copy-on-write
  // duplicate taken here is copied and hashed by a worker.
  // LS0: `logging` and `htr` are each read once, ahead of the image facts. The five engine getters
  // behind the facts run only for a consumer: validation, resource logging, HTR or the registry.
  const bool logging = log_active();
  const uint32_t release_flags = rs::texture_release_flags();
  const bool standby = t_offmain_standby;  // one initial-exec TLS read for both hot-line inputs
  const uint32_t htr = rs::texture_release_admitted_bits(release_flags, standby);
  const ImageFacts facts =
      (g_validation_logs || logging || htr != 0 || rs::registry_on()) ? read_image(image) : ImageFacts();
  ImageCapture capture = describe_image(facts, 0, -1);
  rs::PayloadPtr bytes;
  rs::TextureJobPtr job;
  rs::PayloadCopy copy =
      logging ? copy_payload_identity(facts, image, &bytes, &job) : rs::PayloadCopy();
  // HTR (rs_texture_release.h): one load; zero unless GRC_HEADLESS_TEXTURE_RELEASE is set. The
  // copy (or the worker's duplicate) above was taken from the game's image; only then may the
  // engine get the placeholder instead, so the dummy rasterizer never holds the full copy.
  const Ref *forwarded = image;
  Ref placeholder{nullptr};
  rs::ReleaseSkip release_skip = rs::ReleaseSkip::Inactive;
  int64_t release_ns = -1;
  uint64_t t_release = 0;
  const bool admission_probe = g_test_admission_probe;
  if ((htr & rs::kReleaseActive) != 0) t_release = now_ns();
  const uint32_t raw_mirror_bits = ((htr & rs::kReleaseActive) != 0 || admission_probe)
      ? rs::texture_release_mirror_bits() : 0;
  const uint32_t mirror_bits = rs::texture_release_admitted_bits(
      raw_mirror_bits, standby && !g_test_hot_view_off);
  if (admission_probe && std::this_thread::get_id() != g_main_thread) {
    const bool armed = (mirror_bits & rs::kMirrorStreaming) != 0;
    if (standby && armed) g_test_uncounted_accesses.fetch_add(1, std::memory_order_relaxed);
#if SCENEWIRE_DEV_PATHS
    const char *dir = grc::rs::env("GRC_EVIDENCE_DIR");
    if (dir != nullptr) write_file(path_join(dir, "admission-texture-hot.json"),
        std::string("{\"raw_streaming\":") +
        ((raw_mirror_bits & rs::kMirrorStreaming) != 0 ? "true" : "false") +
        ",\"streaming\":" + (armed ? "true" : "false") + "}");
#endif
  }
  if ((htr & rs::kReleaseActive) != 0) {
    rs::ReleaseInputs in;
    in.logging = logging;
    // The stream and omit-op state from the hot line (rs_texture_release.h kMirrorStreaming,
    // kMirrorOmitArmed), read above, inside the timed predicate. Only an armed omit-op sabotage
    // reaches the mirror, which decides.
    in.streaming = (mirror_bits & rs::kMirrorStreaming) != 0;
    in.omitted = in.streaming && (mirror_bits & rs::kMirrorOmitArmed) != 0 &&
                 omitted("texture_2d_create");
    in.format = facts.format;  // the source's (a host decode's payload format is copy.format)
    in.copy_ok = copy.status == "ok";
    in.has_content = bytes != nullptr || job != nullptr;
    release_skip = rs::release_decision(in, (htr & rs::kReleaseFaultIgnorePredicate) != 0
                                                ? rs::TextureReleaseFault::IgnorePredicate
                                                : rs::TextureReleaseFault::None);
    if (release_skip == rs::ReleaseSkip::None) {
      placeholder.object = rs::texture_release_placeholder();
      if (placeholder.object != nullptr) {
        forwarded = &placeholder;
      } else {
        release_skip = rs::ReleaseSkip::Refused;  // no placeholder: nothing to forward instead
      }
    }
  }
  const uint64_t t_forward = now_ns();
  if ((htr & rs::kReleaseActive) != 0) {
    release_ns = static_cast<int64_t>(t_forward - t_release);  // the forward's clock read ends it
    if (forwarded != image) {
      copy.released = true;
      copy.release_ns = release_ns;
    }
  }
  const RID result = original<FnTexture2dCreate>(kTexture2dCreate)(self, forwarded);
  const uint64_t forward_ns = now_ns() - t_forward;
  // TDR: a synchronous body is coded at rest once the engine has its call (copy_payload's tail,
  // moved after the forward: the engine is not kept waiting on the coding).
  rs::code_at_rest(&bytes);
  rs::code_at_rest(&copy.block_bytes);
  bool unheld = forwarded != image;  // until the mirror takes it
  if (rs::registry_on()) {
    rs::registry_note_texture_create(result.id, to_registry_facts(facts), forwarded != image);
  }
  // An off-main create keeps the image that a following replace needs before queued initialize.
  if (standby || inflight.counted()) hold_note_offmain_create(result.id, image, facts);
  capture.rid = result.id;
  if (g_validation_logs) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_creates.size() < kMaxTextures) {
      g_creates.push_back(capture);
    }
  }
  if (logging) {
    std::unique_lock<std::mutex> test_reader;
    if (const uint32_t ms = g_test_inflight_delay_ms.load(std::memory_order_relaxed);
        ms != 0 && std::this_thread::get_id() != g_main_thread && streaming()) {
      if (!test_reader_delay(ms, &test_reader)) return result;
    }
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("texture_2d_create");
    if (streaming() && !omit) {
      mirror().texture_2d_create(result.id, copy, std::move(bytes), current_frame(), job);
      unheld = false;
    }
    if (job != nullptr) {
      copy.hook_ns = static_cast<int64_t>(now_ns() - t_hook - forward_ns);
    }
    resources().texture_2d_create(tap_context(), result.id, copy, omit, job);
    note_cache_texture(result.id, copy, job);
  }
  if (htr != 0) {
    if ((htr & rs::kReleaseActive) != 0) {
      rs::note_release_decision(release_skip, facts.data_size, release_ns,
                                forwarded != image && unheld);
    }
    if ((htr & rs::kReleaseTimed) != 0) {
      rs::note_release_timing(static_cast<int64_t>(now_ns() - t_hook - forward_ns),
                              static_cast<int64_t>(forward_ns));
    }
  }
  return result;
}

void hook_texture_2d_update(void *self, RID texture, const Ref *image, int layer) {
  OffmainGuard inflight;

  bump(kTexture2dUpdate);
  const uint64_t t_hook = now_ns();
  const bool logging = log_active();  // LS0: read once, ahead of the image facts
  const ImageFacts facts = (g_validation_logs || logging) ? read_image(image) : ImageFacts();
  if (g_validation_logs) {
    ImageCapture capture = describe_image(facts, texture.id, layer);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_updates.size() < kMaxTextures) {
      g_updates.push_back(capture);
    }
  }
  if (rs::registry_on()) {
    // The dummy keeps no update content, so keep a reference to the caller's image.
    if (rs::hold_active()) hold_note_update(texture.id, image, layer);
    else rs::registry_note_texture_update(texture.id);  // LAR6: its getter is no longer the content
  }
  rs::PayloadPtr bytes;
  rs::TextureJobPtr job;
  rs::PayloadCopy copy =
      logging ? copy_payload_identity(facts, image, &bytes, &job) : rs::PayloadCopy();
  const uint64_t t_forward = now_ns();
  original<FnTexture2dUpdate>(kTexture2dUpdate)(self, texture, image, layer);
  const uint64_t forward_ns = now_ns() - t_forward;
  rs::code_at_rest(&bytes);  // TDR: as texture_2d_create, after the engine's call
  rs::code_at_rest(&copy.block_bytes);
  if (logging) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("texture_2d_update");
    // the first reference to a pre-arm texture is this whole-image
    // update (an atlas page growing, an ImageTexture.update): adopt it with the update's own
    // image as its content, `current`; the update below then applies as for any known texture.
    if (rs::adopt_resources_active() && streaming() && !omit && layer == 0 &&
        !mirror().knows_texture(texture.id) && rs::adopt_from_update_begin()) {
      if (job != nullptr) {
        copy.hook_ns = static_cast<int64_t>(now_ns() - t_hook - forward_ns);
      }
      const rs::RecoverInfo recovered = mirror().texture_adopt(
          texture.id, copy, bytes, rs2::AdoptedContent::Current, current_frame(), job);
      adopt_size_override(texture.id);
      resources().texture_adopt(tap_context(), texture.id, copy, "current", "update", job);
      rs::adopt_texture_recovered(texture.id, rs::RecoverPath::Update, current_frame(), recovered);
    }
    if (streaming() && !omit) {
      mirror().texture_2d_update(texture.id, copy, std::move(bytes), layer, current_frame(), job);
    }
    if (job != nullptr) {
      copy.hook_ns = static_cast<int64_t>(now_ns() - t_hook - forward_ns);
    }
    resources().texture_2d_update(tap_context(), texture.id, copy, layer, omit, job);
  }
}

void scenario_note(uint64_t instance, uint64_t scenario);  // VS2, defined below

void hook_free(void *self, RID rid) {
  OffmainGuard inflight(true, "free");
  if (g_test_admission_delay_ms.load(std::memory_order_relaxed) != 0 && inflight.counted())
    g_test_held_free.store(rid.id, std::memory_order_relaxed);

  if (g_internal_any.load(std::memory_order_relaxed) != 0) {
    if (t_internal) {  // the capture's temporary Shader
      original<FnFree>(kFree)(self, rid);
      return;
    }
    if (t_reload_scope && reload_temp(rid.id)) {
      ++g_reload_frees;
      original<FnFree>(kFree)(self, rid);
      return;
    }
  }
  rs::adopt_materials_forget(rid.id);
  bump(kFree);
  log_entry(&g_frees, rids(rid.id));
  // A private CanvasTexture RID of the headless shim is recorded, then forwarded like any other:
  // every owner of the dummy server rejects its index silently (rs_canvas_texture_shim.h).
  rs::canvas_texture_shim().on_free(rid.id, current_frame());
  rs::particles_shim().on_free(rid.id);  // PM5: likewise a private emitter RID
  rs::adopt_resource_freed(rid.id);      // late-arm adoption's per-stream refusals
  if (rs::registry_on()) {
    rs::registry_note_free(rid.id);  // LAR0 (design R5): erased before the call is forwarded
  }
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    scenario_note(rid.id, 0);  // VS2: a freed instance leaves its scenario
  }
  // Arm publishes mirror-enabled and resource-log active with release semantics. Reading both
  // false orders this no-op free before those stores, just as the old locked check could do.
  // Arm resets/enables the mirror and starts the resource log without g_texture_order; no arm
  // step relies on that lock excluding an idle free. Registry erase and every counter above
  // still run. Once either flag is true, retain the original lock and checks unchanged.
  if (streaming() || log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("free");
    if (streaming()) {
      // Before forwarding, so the mapping is gone before the engine can hand the
      // value out again. (The mirror applies omit-op `free` itself.)
      if (g_multimesh_hooked && mirror().knows_multimesh(rid.id)) {
        // PM1 rule 2: a multimesh's free moves its version (rule 12's free line).
        [[maybe_unused]] const rs::Mirror::MultimeshCall r = mirror().multimesh_free(rid.id, current_frame());
#if SCENEWIRE_DEV_PATHS
        g_mm_seen[kFree].fetch_add(1, std::memory_order_relaxed);
        if (r.accepted && !r.omitted) {
          g_mm_accepted[kFree].fetch_add(1, std::memory_order_relaxed);
        }
        if (r.changed) {
          g_mm_changed[kFree].fetch_add(1, std::memory_order_relaxed);
        }
        resources().multimesh_call(tap_context(), "free", rid.id, r.id, r.accepted, r.version,
                                   rs::MultimeshArgs(), r.omitted);
#endif
      } else if (g_particles_hooked && mirror().knows_particles(rid.id)) {
        // PM5: an emitter's free moves its version (the `free` line).
        [[maybe_unused]] const rs::Mirror::ParticlesCall r = mirror().particles_free(rid.id, current_frame());
#if SCENEWIRE_DEV_PATHS
        g_pt_seen[kFree].fetch_add(1, std::memory_order_relaxed);
        if (r.accepted && !r.omitted) {
          g_pt_accepted[kFree].fetch_add(1, std::memory_order_relaxed);
        }
        if (r.changed) {
          g_pt_changed[kFree].fetch_add(1, std::memory_order_relaxed);
        }
        resources().particles_call(tap_context(), "free", rid.id, r.id, r.accepted, r.version,
                                   rs::MultimeshArgs(), r.omitted);
#endif
      } else {
        mirror().free_rid(rid.id, current_frame());
      }
    }
    // Likewise for the texture and mesh hook logs, which log only RIDs they know.
    resources().free_rid(tap_context(), rid.id, omit);
    if (log_active()) {
      // G5a: the hook's own retained mesh-buffer cache leaves with the mesh, omit-op included --
      // a stale free is the same contradiction a stale texture update is, left to show as pixels.
      std::lock_guard<std::mutex> lock(g_mutex);
      if (!omit) {
        g_mesh_buffers.erase(rid.id);
      }
    }
  }
  original<FnFree>(kFree)(self, rid);
}

// --- optional hooks ----------------------------------------------------------

void hook_add_triangle_array(void *self, RID item, const Vector<int32_t> *indices,
                             const Vector<Point2> *points, const Vector<Color> *colors,
                             const Vector<Point2> *uvs, const Vector<int32_t> *bones,
                             const Vector<float> *weights, RID texture, int count) {
  OffmainGuard inflight;

  bump(kAddTriangleArray);
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  if (streaming()) {
    const bool skinned =
        (bones != nullptr && bones->size() > 0) || (weights != nullptr && weights->size() > 0);
    mirror().add_triangle_array(item.id, skinned ? std::vector<int32_t>() : whole_ints(indices),
                                skinned ? std::vector<rs2::Point2>() : whole_points(points),
                                skinned ? std::vector<rs2::Color4>() : whole_colors(colors),
                                skinned ? std::vector<rs2::Point2>() : whole_points(uvs), skinned,
                                texture.id, count, current_frame());
  }
  if (g_validation_logs) {
    GeometryEntry entry;
    entry.item = item.id;
    entry.indices_total = copy_head(indices, &entry.indices);
    entry.points_total = copy_head(points, &entry.points);
    entry.colors_total = copy_head(colors, &entry.colors);
    entry.uvs_total = copy_head(uvs, &entry.uvs);
    entry.bones_total = bones != nullptr ? bones->size() : 0;
    entry.weights_total = weights != nullptr ? weights->size() : 0;
    entry.texture = texture.id;
    entry.count = count;
    log_entry(&g_triangle_arrays, std::move(entry));
  }
  original<FnAddTriangleArray>(kAddTriangleArray)(self, item, indices, points, colors, uvs, bones,
                                                  weights, texture, count);
}

void hook_add_mesh(void *self, RID item, const RID *mesh, const Transform2D *transform,
                   const Color *modulate, RID texture) {
  OffmainGuard inflight;

  bump(kAddMesh);
  if (mesh != nullptr) {
    rs::materialize(mesh->id, rs::RefKind::Mesh);  // G8r: a pre-arm mesh is adopted at first reference
  }
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  // The /4 add_mesh (render-stream-4.md "Command") command, naming the
  // mirror's mesh table entry (an unknown mesh RID becomes `unsupported`/`unknown-mesh`).
  if (streaming()) {
    if (mesh != nullptr && transform != nullptr && modulate != nullptr) {
      mirror().add_mesh(item.id, mesh->id, to_xform(*transform), to_color(*modulate), texture.id,
                        current_frame());
    } else {
      tap_unsupported(item, "canvas_item_add_mesh");
    }
  }
  if (mesh != nullptr && transform != nullptr && modulate != nullptr) {
    AddMeshKey key;
    zero(&key);
    key.item = item.id;
    key.mesh = mesh->id;
    key.transform = *transform;
    key.modulate = *modulate;
    key.texture = texture.id;
    log_entry(&g_add_meshes, pod(key));
  }
  original<FnAddMesh>(kAddMesh)(self, item, mesh, transform, modulate, texture);
}

void hook_add_multimesh(void *self, RID item, RID mesh, RID texture) {
  OffmainGuard inflight;

  bump(kAddMultimesh);
  if (g_multimesh_hooked) {
    // PM1 rule 7: /11's add_multimesh, naming the mirror's multimesh entry (an unknown RID
    // becomes `unsupported`/`unknown-multimesh`).
    rs::materialize(mesh.id, rs::RefKind::Multimesh);  // PM9/LAR2: a pre-arm multimesh, adopted at first reference
    rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
    if (streaming()) {
      mirror().add_multimesh(item.id, mesh.id, texture.id, current_frame());
    }
  } else {
    tap_unsupported(item, "canvas_item_add_multimesh");
  }
  log_entry(&g_add_multimeshes, rids(item.id, mesh.id, texture.id));
  original<FnAddMultimesh>(kAddMultimesh)(self, item, mesh, texture);
}

void hook_add_nine_patch(void *self, RID item, const Rect2 *rect, const Rect2 *source,
                         RID texture, const Vector2 *topleft, const Vector2 *bottomright,
                         int32_t x_axis_mode, int32_t y_axis_mode, bool draw_center,
                         const Color *modulate) {
  OffmainGuard inflight;

  bump(kAddNinePatch);
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  if (streaming() && rect != nullptr && source != nullptr && topleft != nullptr &&
      bottomright != nullptr && modulate != nullptr) {
    mirror().add_nine_patch(item.id, to_rect(*rect), to_rect(*source), texture.id,
                            to_point(*topleft), to_point(*bottomright), x_axis_mode, y_axis_mode,
                            draw_center, to_color(*modulate), current_frame());
  }
  if (rect != nullptr && source != nullptr && topleft != nullptr && bottomright != nullptr &&
      modulate != nullptr) {
    NinePatchKey key;
    zero(&key);
    key.item = item.id;
    key.rect = *rect;
    key.source = *source;
    key.texture = texture.id;
    key.topleft = *topleft;
    key.bottomright = *bottomright;
    key.x_axis_mode = x_axis_mode;
    key.y_axis_mode = y_axis_mode;
    key.modulate = *modulate;
    key.draw_center = draw_center;
    log_entry(&g_nine_patches, pod(key));
  }
  original<FnAddNinePatch>(kAddNinePatch)(self, item, rect, source, texture, topleft, bottomright,
                                          x_axis_mode, y_axis_mode, draw_center, modulate);
}

void hook_add_primitive(void *self, RID item, const Vector<Point2> *points,
                        const Vector<Color> *colors, const Vector<Point2> *uvs, RID texture) {
  OffmainGuard inflight;

  bump(kAddPrimitive);
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  if (streaming()) {
    mirror().add_primitive(item.id, whole_points(points), whole_colors(colors), whole_points(uvs),
                           texture.id, /*polygon=*/false, current_frame());
  }
  if (g_validation_logs) {
    GeometryEntry entry;
    entry.item = item.id;
    entry.points_total = copy_head(points, &entry.points);
    entry.colors_total = copy_head(colors, &entry.colors);
    entry.uvs_total = copy_head(uvs, &entry.uvs);
    entry.texture = texture.id;
    log_entry(&g_primitives, std::move(entry));
  }
  original<FnAddPrimitive>(kAddPrimitive)(self, item, points, colors, uvs, texture);
}

void hook_add_line(void *self, RID item, const Point2 *from, const Point2 *to, const Color *color,
                   float width, bool antialiased) {
  OffmainGuard inflight;

  bump(kAddLine);
  if (streaming() && from != nullptr && to != nullptr && color != nullptr) {
    mirror().add_line(item.id, to_point(*from), to_point(*to), to_color(*color), width,
                      antialiased, current_frame());
  }
  if (from != nullptr && to != nullptr && color != nullptr) {
    LineKey key;
    zero(&key);
    key.item = item.id;
    key.from = *from;
    key.to = *to;
    key.color = *color;
    key.width = width;
    key.antialiased = antialiased;
    log_entry(&g_lines, pod(key));
  }
  original<FnAddLine>(kAddLine)(self, item, from, to, color, width, antialiased);
}

void hook_add_polyline(void *self, RID item, const Vector<Point2> *points,
                       const Vector<Color> *colors, float width, bool antialiased) {
  OffmainGuard inflight;

  bump(kAddPolyline);
  if (streaming()) {
    mirror().add_polyline(item.id, whole_points(points), whole_colors(colors), width, antialiased,
                          /*multiline=*/false, current_frame());
  }
  if (g_validation_logs) {
    GeometryEntry entry;
    entry.item = item.id;
    entry.points_total = copy_head(points, &entry.points);
    entry.colors_total = copy_head(colors, &entry.colors);
    entry.width = width;
    entry.antialiased = antialiased;
    log_entry(&g_polylines, std::move(entry));
  }
  original<FnAddPolyline>(kAddPolyline)(self, item, points, colors, width, antialiased);
}

void hook_add_circle(void *self, RID item, const Point2 *position, float radius,
                     const Color *color, bool antialiased) {
  OffmainGuard inflight;

  bump(kAddCircle);
  if (streaming() && position != nullptr && color != nullptr) {
    mirror().add_circle(item.id, to_point(*position), radius, to_color(*color), antialiased,
                        current_frame());
  }
  if (position != nullptr && color != nullptr) {
    CircleKey key;
    zero(&key);
    key.item = item.id;
    key.position = *position;
    key.radius = radius;
    key.color = *color;
    key.antialiased = antialiased;
    log_entry(&g_circles, pod(key));
  }
  original<FnAddCircle>(kAddCircle)(self, item, position, radius, color, antialiased);
}

PodEntry<ItemTransformKey> item_transform(RID item, const Transform2D &transform) {
  ItemTransformKey key;
  zero(&key);
  key.item = item.id;
  key.transform = transform;
  return pod(key);
}

void hook_add_set_transform(void *self, RID item, const Transform2D *transform) {
  OffmainGuard inflight;

  bump(kAddSetTransform);
  if (streaming() && transform != nullptr) {
    mirror().add_set_transform(item.id, to_xform(*transform), current_frame());
  }
  if (transform != nullptr) {
    log_entry(&g_add_set_transforms, item_transform(item, *transform));
  }
  original<FnItemTransform>(kAddSetTransform)(self, item, transform);
}

void hook_set_transform(void *self, RID item, const Transform2D *transform) {
  OffmainGuard inflight;

  bump(kSetTransform);
  if (transform != nullptr) {
    log_entry(&g_set_transforms, item_transform(item, *transform));
    if (streaming()) {
      mirror().set_transform(item.id, to_xform(*transform), current_frame());
    }
  }
  original<FnItemTransform>(kSetTransform)(self, item, transform);
}

void hook_set_modulate(void *self, RID item, const Color *color) {
  OffmainGuard inflight;

  bump(kSetModulate);
  if (color != nullptr) {
    ItemColorKey key;
    zero(&key);
    key.item = item.id;
    key.color = *color;
    log_entry(&g_set_modulates, pod(key));
    if (streaming()) {
      mirror().set_modulate(item.id, to_color(*color), current_frame());
    }
  }
  original<FnSetModulate>(kSetModulate)(self, item, color);
}

RID hook_canvas_item_create(void *self) {
  OffmainGuard inflight;

  bump(kCanvasItemCreate);
  const RID result = original<FnCreate>(kCanvasItemCreate)(self);
  log_entry(&g_canvas_item_creates, rids(result.id));
  if (streaming()) {
    mirror().canvas_item_create(result.id, current_frame());
  }
  return result;
}

void hook_canvas_item_clear(void *self, RID item) {
  OffmainGuard inflight;

  bump(kCanvasItemClear);
  log_entry(&g_canvas_item_clears, rids(item.id));
  if (streaming()) {
    mirror().clear(item.id, current_frame());
  }
  original<FnRidOnly>(kCanvasItemClear)(self, item);
}

void hook_set_material(void *self, RID item, RID material) {
  OffmainGuard inflight;

  bump(kSetMaterial);
  log_entry(&g_set_materials, rids(item.id, material.id));
  if (streaming() && mirror().set_material(item.id, material.id, current_frame()) &&
      rs::registry_on() && rs::materialize(material.id, rs::RefKind::Material)) {
    // LAR3 (R4): a registered material, adopted here; the item now names a known one.
    mirror().set_material(item.id, material.id, current_frame());
  }
  // Logged for the material census alongside calibrator 8's own taps;
  // the mirror keeps it as the item's `material` field.
  // HC6: the log keeps no registry for this call, so with its lines off there is nothing to do.
#if SCENEWIRE_DEV_PATHS
  if (log_active() && resources().wants_lines()) {
    resources().canvas_item_set_material(tap_context(), item.id, material.id);
  }
#endif
  original<FnSetMaterial>(kSetMaterial)(self, item, material);
}

RID hook_mesh_create(void *self) {
  OffmainGuard inflight;

  bump(kMeshCreate);
  const RID result = original<FnCreate>(kMeshCreate)(self);
  registry_create(result.id, rs::RegistryKind::Mesh);
  log_entry(&g_mesh_creates, rids(result.id));
  const bool logging = log_active();
  if (logging) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("mesh_create");
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!omit && log_active()) {  // LS3: re-checked under the lock
      g_mesh_buffers[result.id];  // an empty surface list, value-initialized
    }
    if (streaming()) {
      mirror().mesh_create(result.id, current_frame());  // G5e: the mesh table (omit-op inside)
    }
    resources().mesh_create(tap_context(), result.id, omit);
  }
  return result;
}

void hook_mesh_add_surface(void *self, RID mesh, const SurfaceDataPrefix *surface) {
  OffmainGuard inflight;

  bump(kMeshAddSurface);
  if (surface != nullptr) {
    MeshSurfaceKey key;
    zero(&key);
    key.mesh = mesh.id;
    key.primitive = surface->primitive;
    key.format = surface->format;
    key.vertex_data_size = surface->vertex_data.size();
    key.attribute_data_size = surface->attribute_data.size();
    key.skin_data_size = surface->skin_data.size();
    key.vertex_count = surface->vertex_count;
    key.index_data_size = surface->index_data.size();
    key.index_count = surface->index_count;
    key.aabb = surface->aabb;
    log_entry(&g_mesh_surfaces, pod(key));
  }
  // Gate 5 (G5a, D6): whole-surface copy at the hook, classified (D7), hashed into a GRM1
  // payload, and appended to the hook's own retained-buffer cache (so a later region update can
  // re-hash the whole surface) and to evidence/resources.jsonl.
  if (surface != nullptr && log_active()) {
    MeshSurfaceBuffer buffer;
    rs::MeshSurfaceInput input;
    input.copy = copy_mesh_surface(*surface, &buffer, &input.bytes);
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("mesh_add_surface");
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!omit && log_active()) {  // LS3: re-checked under the lock
      g_mesh_buffers[mesh.id].push_back(std::move(buffer));
    }
    if (streaming()) {
      mirror().mesh_add_surface(mesh.id, input, current_frame());
    }
    resources().mesh_add_surface(tap_context(), mesh.id, input.copy, omit);
  }
  original<FnMeshAddSurface>(kMeshAddSurface)(self, mesh, surface);
}

PodEntry<RegionKey> region(RID mesh, int surface, int offset, const Vector<uint8_t> *data) {
  RegionKey key;
  zero(&key);
  key.mesh = mesh.id;
  key.surface = surface;
  key.offset = offset;
  key.data_size = data != nullptr ? data->size() : 0;
  const int64_t head = key.data_size < static_cast<int64_t>(kMaxRegionBytes)
                           ? key.data_size
                           : static_cast<int64_t>(kMaxRegionBytes);
  if (head > 0) {
    std::memcpy(key.head, data->ptr(), static_cast<size_t>(head));
  }
  key.head_size = static_cast<uint32_t>(head > 0 ? head : 0);
  return pod(key);
}

// Gate 5 (G5a, D6, D8, Q3a): one of the four mesh_surface_update_*_region hooks. `which` selects
// the retained buffer; the counters.json capture (`region()` above) is unchanged -- it still
// keeps only a 64-byte head for deduplication -- but the hook's own copy for resources.jsonl is
// always the whole `p_data` applied in place, as D6 requires. Bounds are checked exactly as
// GLES3 would (gles3m:536-594): out of range or empty is "rejected" and changes nothing; an
// unknown mesh or surface index is "unknown"; a surface already `unsupported` (D7) only bumps the
// version. The omit-op sabotage leaves the retained bytes stale, as
// for a texture.
enum class MeshBuffer { kVertex, kAttribute, kSkin, kIndex };

const char *mesh_buffer_name(MeshBuffer which) {
  switch (which) {
    case MeshBuffer::kVertex:
      return "vertex";
    case MeshBuffer::kAttribute:
      return "attribute";
    case MeshBuffer::kSkin:
      return "skin";
    case MeshBuffer::kIndex:
      return "index";
  }
  return "";
}

const char *mesh_region_op_name(MeshBuffer which) {
  switch (which) {
    case MeshBuffer::kVertex:
      return "mesh_surface_update_vertex_region";
    case MeshBuffer::kAttribute:
      return "mesh_surface_update_attribute_region";
    case MeshBuffer::kSkin:
      return "mesh_surface_update_skin_region";
    case MeshBuffer::kIndex:
      return "mesh_surface_update_index_region";
  }
  return "";
}

std::vector<uint8_t> *mesh_buffer_field(MeshSurfaceBuffer *buffer, MeshBuffer which) {
  switch (which) {
    case MeshBuffer::kVertex:
      return &buffer->vertex_data;
    case MeshBuffer::kAttribute:
      return &buffer->attribute_data;
    case MeshBuffer::kSkin:
      return &buffer->skin_data;
    case MeshBuffer::kIndex:
      return &buffer->index_data;
  }
  return nullptr;
}

void handle_mesh_region_update(MeshBuffer which, RID mesh, int32_t surface, int32_t offset,
                               const Vector<uint8_t> *data) {
  if (!log_active()) {
    return;
  }
  const int64_t bytes = data != nullptr ? data->size() : 0;
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted(mesh_region_op_name(which));
  std::lock_guard<std::mutex> lock(g_mutex);
  const char *outcome = "unknown";
  rs::MeshSurfaceInput updated;
  const rs::MeshSurfaceInput *new_surface = nullptr;
  rs::MeshRegionWrite write;
  const rs::MeshRegionWrite *new_write = nullptr;
  auto it = g_mesh_buffers.find(mesh.id);
  if (it != g_mesh_buffers.end() && surface >= 0 &&
      static_cast<size_t>(surface) < it->second.size()) {
    MeshSurfaceBuffer &buffer = it->second[static_cast<size_t>(surface)];
    if (!buffer.ok) {
      outcome = "applied";  // Q3b: an already-unsupported surface only bumps the version.
    } else {
      std::vector<uint8_t> *field = mesh_buffer_field(&buffer, which);
      const bool in_bounds = data != nullptr && bytes > 0 && offset >= 0 &&
                             static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) <=
                                 field->size();
      if (!in_bounds) {
        outcome = "rejected";
      } else {
        outcome = "applied";
        if (!omit) {
          std::memcpy(field->data() + offset, data->ptr(), static_cast<size_t>(bytes));
          // the mirror writes the same bytes into its own copy of
          // the payload; only the hook log's line needs the re-encoded surface's hash.
          size_t base = buffer.payload_data_offset;
          if (which != MeshBuffer::kVertex) {
            base += buffer.vertex_data.size();
          }
          if (which == MeshBuffer::kSkin || which == MeshBuffer::kIndex) {
            base += buffer.attribute_data.size();
          }
          if (which == MeshBuffer::kIndex) {
            base += buffer.skin_data.size();
          }
          write.offset = base + static_cast<size_t>(offset);
          write.data = data->ptr();
          write.size = static_cast<size_t>(bytes);
          new_write = &write;
          if (resources().wants_lines()) {
            updated.copy = rehash_mesh_surface(buffer, &updated.bytes);
            updated.bytes.reset();
            g_mesh_region_rehashes.fetch_add(1, std::memory_order_relaxed);
          } else {
            // The log's registry keeps the surface's status only; no line is formatted (HC1).
            updated.copy.status = "ok";
            updated.copy.primitive = buffer.primitive;
            updated.copy.format = buffer.format;
            updated.copy.vertex_count = buffer.vertex_count;
            updated.copy.index_count = buffer.index_count;
          }
          new_surface = &updated;
        }
      }
    }
  }
  if (streaming()) {
    // G5e: the mirror takes the hook's verdict (D8) and the re-encoded whole surface.
    mirror().mesh_surface_update_region(mesh.id, mesh_region_op_name(which), surface,
                                        std::strcmp(outcome, "applied") == 0, new_write,
                                        current_frame());
  }
  resources().mesh_surface_update_region(tap_context(), mesh.id, mesh_buffer_name(which), surface,
                                         offset, bytes, outcome,
                                         new_surface != nullptr ? &new_surface->copy : nullptr,
                                         omit);
}

void hook_mesh_update_vertex_region(void *self, RID mesh, int surface, int offset,
                                    const Vector<uint8_t> *data) {
  OffmainGuard inflight;

  bump(kMeshUpdateVertexRegion);
  log_entry(&g_vertex_regions, region(mesh, surface, offset, data));
  handle_mesh_region_update(MeshBuffer::kVertex, mesh, surface, offset, data);
  original<FnMeshUpdateRegion>(kMeshUpdateVertexRegion)(self, mesh, surface, offset, data);
}

void hook_mesh_update_attribute_region(void *self, RID mesh, int surface, int offset,
                                       const Vector<uint8_t> *data) {
  OffmainGuard inflight;

  bump(kMeshUpdateAttributeRegion);
  log_entry(&g_attribute_regions, region(mesh, surface, offset, data));
  handle_mesh_region_update(MeshBuffer::kAttribute, mesh, surface, offset, data);
  original<FnMeshUpdateRegion>(kMeshUpdateAttributeRegion)(self, mesh, surface, offset, data);
}

void hook_mesh_clear(void *self, RID mesh) {
  OffmainGuard inflight;

  bump(kMeshClear);
  log_entry(&g_mesh_clears, rids(mesh.id));
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("mesh_clear");
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!omit) {
      auto it = g_mesh_buffers.find(mesh.id);
      if (it != g_mesh_buffers.end()) {
        it->second.clear();
      }
    }
    if (streaming()) {
      mirror().mesh_clear(mesh.id, current_frame());
    }
    resources().mesh_clear(tap_context(), mesh.id, omit);
  }
  original<FnRidOnly>(kMeshClear)(self, mesh);
}

void hook_mesh_set_custom_aabb(void *self, RID mesh, const AABB *aabb) {
  OffmainGuard inflight;

  bump(kMeshSetCustomAabb);
  if (aabb != nullptr) {
    MeshAabbKey key;
    zero(&key);
    key.mesh = mesh.id;
    key.aabb = *aabb;
    log_entry(&g_mesh_aabbs, pod(key));
  }
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming() && aabb != nullptr) {
      // G5e: the mesh entry's custom AABB (position xyz, size xyz).
      mirror().mesh_set_custom_aabb(mesh.id,
                                    {aabb->position.x, aabb->position.y, aabb->position.z,
                                     aabb->size.x, aabb->size.y, aabb->size.z},
                                    current_frame());
    }
    resources().mesh_set_custom_aabb(tap_context(), mesh.id, omitted("mesh_set_custom_aabb"));
  }
  original<FnMeshSetCustomAabb>(kMeshSetCustomAabb)(self, mesh, aabb);
}

// --- calibrator 7 hooks --------------------------------

// mesh_create_from_surfaces: RenderingServerDefault allocates and adds every surface directly in
// mesh storage (rsd.h:332-356), so neither mesh_create nor mesh_add_surface is called through the
// vtable -- this is the ONLY place a loaded ArrayMesh's surfaces are seen. Each surface is copied,
// classified and hashed exactly as a plain mesh_add_surface's is.
RID hook_mesh_create_from_surfaces(void *self, const Vector<SurfaceDataPrefix> *surfaces,
                                   int32_t blend_shape_count) {
  OffmainGuard inflight;

  bump(kMeshCreateFromSurfaces);
  const RID result =
      original<FnMeshCreateFromSurfaces>(kMeshCreateFromSurfaces)(self, surfaces, blend_shape_count);
  registry_create(result.id, rs::RegistryKind::Mesh);
  log_entry(&g_mesh_create_from_surfaces_calls,
           rids(result.id, surfaces != nullptr ? static_cast<uint64_t>(surfaces->size()) : 0));
  if (log_active()) {
    std::vector<MeshSurfaceBuffer> buffers;
    std::vector<rs::MeshSurfaceInput> inputs;
    std::vector<rs::MeshSurfaceCopy> copies;
    const int64_t count = surfaces != nullptr ? surfaces->size() : 0;
    for (int64_t i = 0; i < count; ++i) {
      MeshSurfaceBuffer buffer;
      rs::MeshSurfaceInput input;
      input.copy = copy_mesh_surface(surfaces->ptr()[i], &buffer, &input.bytes);
      copies.push_back(input.copy);
      inputs.push_back(std::move(input));
      buffers.push_back(std::move(buffer));
    }
    // A loader thread may get here: the identity lock orders it against
    // the main thread's mesh taps for the mirror and the log alike.
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("mesh_create_from_surfaces");
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!omit && log_active()) {  // LS3: re-checked under the lock
      g_mesh_buffers[result.id] = std::move(buffers);
    }
    if (streaming()) {
      mirror().mesh_create_from_surfaces(result.id, inputs, current_frame());
    }
    resources().mesh_create_from_surfaces(tap_context(), result.id, copies, omit);
  }
  return result;
}

void hook_mesh_update_skin_region(void *self, RID mesh, int surface, int offset,
                                  const Vector<uint8_t> *data) {
  OffmainGuard inflight;

  bump(kMeshUpdateSkinRegion);
  log_entry(&g_skin_regions, region(mesh, surface, offset, data));
  handle_mesh_region_update(MeshBuffer::kSkin, mesh, surface, offset, data);
  original<FnMeshUpdateRegion>(kMeshUpdateSkinRegion)(self, mesh, surface, offset, data);
}

void hook_mesh_update_index_region(void *self, RID mesh, int surface, int offset,
                                   const Vector<uint8_t> *data) {
  OffmainGuard inflight;

  bump(kMeshUpdateIndexRegion);
  log_entry(&g_index_regions, region(mesh, surface, offset, data));
  handle_mesh_region_update(MeshBuffer::kIndex, mesh, surface, offset, data);
  original<FnMeshUpdateRegion>(kMeshUpdateIndexRegion)(self, mesh, surface, offset, data);
}

void hook_mesh_surface_remove(void *self, RID mesh, int surface) {
  OffmainGuard inflight;

  bump(kMeshSurfaceRemove);
  log_entry(&g_mesh_surface_removes, item_value(mesh, surface));
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("mesh_surface_remove");
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!omit) {
      auto it = g_mesh_buffers.find(mesh.id);
      if (it != g_mesh_buffers.end() && surface >= 0 &&
          static_cast<size_t>(surface) < it->second.size()) {
        it->second.erase(it->second.begin() + surface);
      }
    }
    if (streaming()) {
      mirror().mesh_surface_remove(mesh.id, surface, current_frame());
    }
    resources().mesh_surface_remove(tap_context(), mesh.id, surface, omit);
  }
  original<FnRidInt>(kMeshSurfaceRemove)(self, mesh, surface);
}

// canvas_item_add_multiline: draw_multiline and draw_dashed_line's dashes (ci.cpp:697-731,
// :771-784) reach this hook, which was unhooked before calibrator 7 and silently dropped both
// (rs-gate5-geometry-engine-facts). Typed unsupported until /4; since G5d the /4 add_multiline
// command (whole arrays); counters.json is truncated like every other optional geometry op.
void hook_add_multiline(void *self, RID item, const Vector<Point2> *points,
                        const Vector<Color> *colors, float width, bool antialiased) {
  OffmainGuard inflight;

  bump(kAddMultiline);
  if (streaming()) {
    mirror().add_polyline(item.id, whole_points(points), whole_colors(colors), width, antialiased,
                          /*multiline=*/true, current_frame());
  }
  if (g_validation_logs) {
    GeometryEntry entry;
    entry.item = item.id;
    entry.points_total = copy_head(points, &entry.points);
    entry.colors_total = copy_head(colors, &entry.colors);
    entry.width = width;
    entry.antialiased = antialiased;
    log_entry(&g_multilines, std::move(entry));
  }
  original<FnAddPolyline>(kAddMultiline)(self, item, points, colors, width, antialiased);
}

void hook_add_particles(void *self, RID item, RID particles, RID texture) {
  OffmainGuard inflight;

  bump(kAddParticles);
  if (g_particles_hooked) {
    // PM5 ("The command"): /12's add_particles, naming the mirror's emitter (an unknown RID
    // becomes `unsupported`/`unknown-particles`).
    rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
    rs::materialize(particles.id, rs::RefKind::Particles);  // PM7, LAR5: a pre-arm emitter, from the registry
    if (streaming()) {
      mirror().add_particles(item.id, particles.id, texture.id, current_frame());
    }
  } else {
    tap_unsupported(item, "canvas_item_add_particles");
  }
  log_entry(&g_add_particles, rids(item.id, particles.id, texture.id));
  original<FnAddMultimesh>(kAddParticles)(self, item, particles, texture);
}

void hook_add_animation_slice(void *self, RID item, double animation_length, double slice_begin,
                              double slice_end, double offset) {
  OffmainGuard inflight;

  bump(kAddAnimationSlice);
  tap_unsupported(item, "canvas_item_add_animation_slice");
  AnimationSliceKey key;
  zero(&key);
  key.item = item.id;
  key.animation_length = static_cast<float>(animation_length);
  key.slice_begin = static_cast<float>(slice_begin);
  key.slice_end = static_cast<float>(slice_end);
  key.offset = static_cast<float>(offset);
  log_entry(&g_animation_slices, pod(key));
  original<FnAddAnimationSlice>(kAddAnimationSlice)(self, item, animation_length, slice_begin,
                                                    slice_end, offset);
}

// canvas_item_attach_skeleton: a null skeleton (Polygon2D's per-draw call, D1d) is free and
// leaves no trace; a non-null one is reported in Snapshot::unsupported only, as a non-null
// material is (D2, D16).
void hook_attach_skeleton(void *self, RID item, RID skeleton) {
  OffmainGuard inflight;

  bump(kAttachSkeleton);
  log_entry(&g_attach_skeletons, rids(item.id, skeleton.id));
  if (streaming()) {
    mirror().attach_skeleton(item.id, skeleton.id, current_frame());
  }
  original<FnSetMaterial>(kAttachSkeleton)(self, item, skeleton);
}

RID hook_shader_create_from_code(void *self, const void *code, const void *path_hint) {
  OffmainGuard inflight;

  if (internal_work()) {  // The capture's temporary Shader needs only a valid empty server RID.
    RID made{};
    if (!g_omitted[kShaderCreate]) {
      made = original<FnCreate>(kShaderCreate)(self);
    } else {
      // Older calibrations omit this optional hook, so the bind dispatches the untouched
      // engine slot. Never dispatch through the bind when the create hook is installed.
      const auto bind = method_bind("RenderingServer", "shader_create", 529393457LL);
      if (bind != nullptr && g_iface.object_method_bind_ptrcall != nullptr) {
        g_iface.object_method_bind_ptrcall(bind, self, nullptr, &made);
      }
    }
    if (t_internal_code != nullptr) {
      *t_internal_code = rs::decode_string(code);
    }
    if (t_internal_rid != nullptr) {
      *t_internal_rid = made.id;
    }
    return made;
  }
  bump(kShaderCreateFromCode);
  const RID result =
      original<FnShaderCreateFromCode>(kShaderCreateFromCode)(self, code, path_hint);
  rs::adopt_materials_forget(result.id);
  registry_create(result.id, rs::RegistryKind::Shader);
  if (rs::registry_on() && result.id != 0) {  // LAR3: the code the server was given, by reference
    rs::registry_note_shader_code(result.id, registry_held_string(code));
  }
  log_entry(&g_shader_creates, rids(result.id));
  if (log_active()) {
    rs::ShaderCodeInput input;
    input.copy = copy_shader_code(code, &input.bytes);
    // Loader threads create shaders too (Q1g): one order for the mirror's and the log's ids.
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("shader_create_from_code");
    if (streaming()) {
      mirror().shader_create_from_code(result.id, input, current_frame());  // omit-op inside
    }
    resources().shader_create_from_code(tap_context(), result.id, input.copy, omit);
  }
  return result;
}

void hook_shader_set_code(void *self, RID shader, const void *code) {
  OffmainGuard inflight(true, "shader-set-code");

  if (internal_work()) {  // G8m (D4)
    original<FnShaderSetCode>(kShaderSetCode)(self, shader, code);
    return;
  }
  bump(kShaderSetCode);
  log_entry(&g_shader_codes, rids(shader.id));
  if (log_active()) {
    rs::ShaderCodeInput input;
    input.copy = copy_shader_code(code, &input.bytes);
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("shader_set_code");
    if (streaming()) {
      mirror().shader_set_code(shader.id, input, current_frame());
    }
    resources().shader_set_code(tap_context(), shader.id, input.copy, omit);
  }
  original<FnShaderSetCode>(kShaderSetCode)(self, shader, code);
  if (rs::registry_on()) {  // LAR3: the last code wins (R5)
    rs::registry_note_shader_code(shader.id, registry_held_string(code));
  }
  rs::adopt_materials_forget(shader.id);
}

void hook_material_set_param(void *self, RID material, const void *name, const void *value) {
  OffmainGuard inflight;

  if (internal_work()) {  // G8m: the capture's own temporary objects pass straight through
    original<FnMaterialSetParam>(kMaterialSetParam)(self, material, name, value);
    return;
  }
  bump(kMaterialSetParam);
  log_entry(&g_material_params, rids(material.id));
  std::string param_name;
  if (log_active()) {
    param_name = rs::decode_string_name(name);
    rs::DecodedParam decoded;
    const rs::MaterialParamCopy copy = decode_material_param(value, &decoded);
    if (decoded.type == "rid" && decoded.status == "ok") {
      rs::materialize_param_texture(decoded.tex_rid);  // G8r
    }
    if (decoded.type == "array") {
      note_array_param(param_name, decoded);  // PM7: counters.json captured.array_params
    }
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("material_set_param");
    if (streaming()) {
      mirror().material_set_param(material.id, param_name, decoded, current_frame());
    }
    resources().material_set_param(tap_context(), material.id, param_name, copy, omit);
  }
  original<FnMaterialSetParam>(kMaterialSetParam)(self, material, name, value);
  if (rs::registry_on()) {  // LAR3
    registry_param(material.id, name, value);
  }
  // Invalidate after forwarding: a getter between hook entry and the engine mutation must
  // not leave an old value cached after this setter completes.
  rs::adopt_materials_param_changed(material.id, name);
}

// --- calibrator 8 hooks --------------------------------

RID hook_shader_create(void *self) {
  OffmainGuard inflight;

  bump(kShaderCreate);
  const RID result = original<FnCreate>(kShaderCreate)(self);
  rs::adopt_materials_forget(result.id);
  registry_create(result.id, rs::RegistryKind::Shader);
  log_entry(&g_shader_create_calls, rids(result.id));
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("shader_create");
    if (streaming()) {
      mirror().shader_create(result.id, current_frame());
    }
    resources().shader_create(tap_context(), result.id, omit);
  }
  return result;
}

void hook_shader_set_default_texture_parameter(void *self, RID shader, const void *name,
                                               RID texture, int32_t index) {
  OffmainGuard inflight;

  bump(kShaderSetDefaultTextureParameter);
  ShaderDefaultTextureKey key;
  zero(&key);
  key.shader = shader.id;
  key.texture = texture.id;
  key.index = index;
  log_entry(&g_shader_default_textures, pod(key));
  if (log_active()) {
    const std::string param_name = rs::decode_string_name(name);
    rs::materialize(texture.id, rs::RefKind::Texture);
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("shader_set_default_texture_parameter");
    if (streaming()) {
      mirror().shader_set_default_texture_parameter(shader.id, param_name, texture.id, index,
                                                    current_frame());
    }
    resources().shader_set_default_texture_parameter(tap_context(), shader.id, param_name,
                                                      texture.id, index, omit);
  } else {
    rs::materialize(texture.id, rs::RefKind::Texture);
  }
  original<FnShaderSetDefaultTextureParameter>(kShaderSetDefaultTextureParameter)(
      self, shader, name, texture, index);
  if (rs::registry_on()) {  // LAR3
    rs::registry_note_shader_default_texture(shader.id, rs::decode_string_name(name), texture.id,
                                             index);
  }
  rs::adopt_materials_forget(shader.id);
}

RID hook_material_create(void *self) {
  OffmainGuard inflight;

  if (internal_work()) {  // G8m: the capture's own temporary objects pass straight through
    return original<FnCreate>(kMaterialCreate)(self);
  }
  bump(kMaterialCreate);
  const RID result = original<FnCreate>(kMaterialCreate)(self);
  rs::adopt_materials_forget(result.id);
  registry_create(result.id, rs::RegistryKind::Material);
  log_entry(&g_material_create_calls, rids(result.id));
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("material_create");
    if (streaming()) {
      mirror().material_create(result.id, current_frame());
    }
    resources().material_create(tap_context(), result.id, omit);
  }
  return result;
}

RID hook_material_create_from_shader(void *self, RID next_pass, int32_t priority, RID shader) {
  OffmainGuard inflight;

  if (internal_work()) {  // G8m: the capture's own temporary objects pass straight through
    return original<FnMaterialCreateFromShader>(kMaterialCreateFromShader)(self, next_pass,
                                                                            priority, shader);
  }
  bump(kMaterialCreateFromShader);
  const RID result = original<FnMaterialCreateFromShader>(kMaterialCreateFromShader)(
      self, next_pass, priority, shader);
  rs::adopt_materials_forget(result.id);
  registry_create(result.id, rs::RegistryKind::Material);
  if (rs::registry_on()) {
    rs::registry_note_material_next_pass(result.id, next_pass.id);
    rs::registry_note_material_priority(result.id, priority);
    if (shader.id != 0) {
      rs::registry_note_material_shader(result.id, shader.id);  // LAR3
    }
    rs::materialize(shader.id, rs::RefKind::Shader);  // LAR3 (R4): a registered shader the mirror does not know
  }
  MaterialShaderKey key;
  zero(&key);
  key.material = result.id;
  key.shader = shader.id;
  log_entry(&g_material_create_from_shader_calls, pod(key));
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("material_create_from_shader");
    if (streaming()) {
      mirror().material_create_from_shader(result.id, shader.id, current_frame());
    }
    resources().material_create_from_shader(tap_context(), result.id, shader.id, omit);
  }
  return result;
}

void hook_material_set_shader(void *self, RID material, RID shader) {
  OffmainGuard inflight;

  if (internal_work()) {  // G8m: the capture's own temporary objects pass straight through
    original<FnSetMaterial>(kMaterialSetShader)(self, material, shader);
    return;
  }
  bump(kMaterialSetShader);
  log_entry(&g_material_set_shaders, rids(material.id, shader.id));
  if (rs::registry_on()) {
    rs::registry_note_material_shader(material.id, shader.id);  // LAR3
    rs::materialize(shader.id, rs::RefKind::Shader);  // LAR3 (R4): a registered shader the mirror does not know
  }
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("material_set_shader");
    if (streaming()) {
      mirror().material_set_shader(material.id, shader.id, current_frame());
    }
    resources().material_set_shader(tap_context(), material.id, shader.id, omit);
  }
  original<FnSetMaterial>(kMaterialSetShader)(self, material, shader);
  rs::adopt_materials_forget(material.id);
}

// canvas_set_modulate: the colour itself is not a material parameter (Q2's "never to
// counters.json" rule does not cover it), so it is captured fully here, as canvas_item_set_
// modulate/_self_modulate already are; the hook log's own line (kind:"item-material") is
// presence-only. Since G55d the mirror keeps it as the canvas's `modulate` (D10).
void hook_set_canvas_modulate(void *self, RID canvas, const Color *color) {
  OffmainGuard inflight;

  bump(kSetCanvasModulate);
  if (color != nullptr) {
    ItemColorKey key;
    zero(&key);
    key.item = canvas.id;
    key.color = *color;
    log_entry(&g_canvas_set_modulates, pod(key));
    if (streaming()) {
      mirror().canvas_set_modulate(canvas.id, to_color(*color), current_frame());
    }
  }
  if (log_active()) {
    resources().canvas_set_modulate(tap_context(), canvas.id);
  }
  original<FnSetModulate>(kSetCanvasModulate)(self, canvas, color);
}

void hook_set_use_parent_material(void *self, RID item, bool enable) {
  OffmainGuard inflight;

  bump(kSetUseParentMaterial);
  log_entry(&g_set_use_parent_materials, item_value(item, enable ? 1 : 0));
  if (streaming()) {
    mirror().set_use_parent_material(item.id, enable, current_frame());
  }
  if (log_active()) {
    resources().canvas_item_set_use_parent_material(tap_context(), item.id, enable);
  }
  original<FnRidBool>(kSetUseParentMaterial)(self, item, enable);
}

// canvas_item_set_instance_shader_parameter: counters.json keeps only the item RID (Q2); the
// decoded name and value go to the hook log alone.
void hook_set_instance_shader_parameter(void *self, RID item, const void *name,
                                        const void *value) {
  OffmainGuard inflight;

  bump(kSetInstanceShaderParameter);
  log_entry(&g_set_instance_shader_parameters, rids(item.id));
  if (log_active() || streaming()) {
    const std::string param_name = rs::decode_string_name(name);
    rs::DecodedParam decoded;
    const rs::MaterialParamCopy copy = decode_material_param(value, &decoded);
    if (decoded.type == "rid" && decoded.status == "ok") {
      rs::materialize_param_texture(decoded.tex_rid);  // G8r
    }
    if (streaming()) {
      mirror().set_instance_shader_parameter(item.id, param_name, decoded, current_frame());
    }
    if (log_active()) {
      resources().canvas_item_set_instance_shader_parameter(tap_context(), item.id, param_name,
                                                             copy);
    }
  }
  original<FnMaterialSetParam>(kSetInstanceShaderParameter)(self, item, name, value);
}

void hook_canvas_light_attach_to_canvas(void *self, RID light, RID canvas) {
  OffmainGuard inflight;

  bump(kCanvasLightAttachToCanvas);
  log_entry(&g_canvas_light_attaches, rids(light.id, canvas.id));
  if (streaming()) {
    mirror().canvas_light_attach_to_canvas(light.id, canvas.id, current_frame());
  }
  if (log_active()) {
    resources().canvas_light_attach_to_canvas(tap_context(), light.id, canvas.id);
  }
  original<FnSetMaterial>(kCanvasLightAttachToCanvas)(self, light, canvas);
}

// --- calibrator 9 hooks: decoded, hook-logged and mirror-tapped
// ----------------------------------------------------------------------------

void hook_viewport_remove_canvas(void *self, RID viewport, RID canvas) {
  OffmainGuard inflight;

  bump(kViewportRemoveCanvas);
  log_entry(&g_viewport_remove_canvases, rids(viewport.id, canvas.id));
  if (streaming()) {
    mirror().viewport_remove_canvas(viewport.id, canvas.id, current_frame());
  }
  if (log_active()) {
    resources().viewport_remove_canvas(tap_context(), viewport.id, canvas.id);
  }
  original<FnSetMaterial>(kViewportRemoveCanvas)(self, viewport, canvas);
}

void hook_viewport_set_global_canvas_transform(void *self, RID viewport,
                                                const Transform2D *transform) {
  OffmainGuard inflight;

  bump(kViewportSetGlobalCanvasTransform);
  if (transform != nullptr) {
    ViewportTransformKey key;
    zero(&key);
    key.viewport = viewport.id;
    key.transform = *transform;
    log_entry(&g_viewport_global_canvas_transforms, pod(key));
    if (streaming()) {
      mirror().viewport_set_global_canvas_transform(viewport.id, to_xform(*transform),
                                                    current_frame());
    }
    if (log_active()) {
      resources().viewport_set_global_canvas_transform(tap_context(), viewport.id,
                                                        &transform->columns[0].x);
    }
  }
  original<FnViewportSetGlobalCanvasTransform>(kViewportSetGlobalCanvasTransform)(self, viewport,
                                                                                   transform);
}

void hook_viewport_set_canvas_stacking(void *self, RID viewport, RID canvas, int32_t layer,
                                        int32_t sublayer) {
  OffmainGuard inflight;

  bump(kViewportSetCanvasStacking);
  CanvasStackingKey key;
  zero(&key);
  key.viewport = viewport.id;
  key.canvas = canvas.id;
  key.layer = layer;
  key.sublayer = sublayer;
  log_entry(&g_canvas_stackings, pod(key));
  if (streaming()) {
    mirror().viewport_set_canvas_stacking(viewport.id, canvas.id, layer, sublayer,
                                          current_frame());
  }
  if (log_active()) {
    resources().viewport_set_canvas_stacking(tap_context(), viewport.id, canvas.id, layer,
                                              sublayer);
  }
  original<FnViewportSetCanvasStacking>(kViewportSetCanvasStacking)(self, viewport, canvas, layer,
                                                                     sublayer);
}

// canvas_set_item_mirroring's real ABI takes two RIDs (p_canvas, p_item); see the ABI comment
// block above.
void hook_canvas_set_item_mirroring(void *self, RID canvas, RID item, const Point2 *mirroring) {
  OffmainGuard inflight;

  bump(kCanvasSetItemMirroring);
  if (mirroring != nullptr) {
    CanvasItemMirroringKey key;
    zero(&key);
    key.canvas = canvas.id;
    key.item = item.id;
    key.mirroring = *mirroring;
    log_entry(&g_canvas_item_mirrorings, pod(key));
    if (streaming()) {
      mirror().canvas_set_item_mirroring(canvas.id, item.id, mirroring->x, mirroring->y,
                                         current_frame());
    }
    if (log_active()) {
      resources().canvas_set_item_mirroring(tap_context(), canvas.id, item.id, &mirroring->x);
    }
  }
  original<FnCanvasSetItemMirroring>(kCanvasSetItemMirroring)(self, canvas, item, mirroring);
}

void hook_canvas_set_item_repeat(void *self, RID item, const Point2 *repeat_size,
                                  int32_t repeat_times) {
  OffmainGuard inflight;

  bump(kCanvasSetItemRepeat);
  if (repeat_size != nullptr) {
    CanvasItemRepeatKey key;
    zero(&key);
    key.item = item.id;
    key.repeat_size = *repeat_size;
    key.repeat_times = repeat_times;
    log_entry(&g_canvas_item_repeats, pod(key));
    if (streaming()) {
      mirror().canvas_set_item_repeat(item.id, repeat_size->x, repeat_size->y, repeat_times,
                                      current_frame());
    }
    if (log_active()) {
      resources().canvas_set_item_repeat(tap_context(), item.id, &repeat_size->x, repeat_times);
    }
  }
  original<FnCanvasSetItemRepeat>(kCanvasSetItemRepeat)(self, item, repeat_size, repeat_times);
}

void hook_canvas_set_parent(void *self, RID canvas, RID parent, float scale) {
  OffmainGuard inflight;

  bump(kCanvasSetParent);
  CanvasParentKey key;
  zero(&key);
  key.canvas = canvas.id;
  key.parent = parent.id;
  key.scale = scale;
  log_entry(&g_canvas_set_parents, pod(key));
  if (streaming()) {
    mirror().canvas_set_parent(canvas.id, parent.id, current_frame());
  }
  if (log_active()) {
    resources().canvas_set_parent(tap_context(), canvas.id, parent.id);
  }
  original<FnCanvasSetParent>(kCanvasSetParent)(self, canvas, parent, scale);
}

// --- calibrator 3 hooks --------------------------------------------------------

void hook_viewport_attach_canvas(void *self, RID viewport, RID canvas) {
  OffmainGuard inflight;

  bump(kViewportAttachCanvas);
  log_entry(&g_viewport_attaches, rids(viewport.id, canvas.id));
  if (streaming()) {
    mirror().viewport_attach_canvas(viewport.id, canvas.id, current_frame());
  }
  original<FnSetMaterial>(kViewportAttachCanvas)(self, viewport, canvas);
}

void hook_viewport_set_canvas_transform(void *self, RID viewport, RID canvas,
                                        const Transform2D *transform) {
  OffmainGuard inflight;

  bump(kViewportSetCanvasTransform);
  if (transform != nullptr) {
    ViewportCanvasTransformKey key;
    zero(&key);
    key.viewport = viewport.id;
    key.canvas = canvas.id;
    key.transform = *transform;
    log_entry(&g_viewport_canvas_transforms, pod(key));
    if (streaming()) {
      mirror().viewport_set_canvas_transform(viewport.id, canvas.id, to_xform(*transform),
                                             current_frame());
    }
  }
  original<FnViewportSetCanvasTransform>(kViewportSetCanvasTransform)(self, viewport, canvas,
                                                                      transform);
}

RID hook_canvas_create(void *self) {
  OffmainGuard inflight;

  bump(kCanvasCreate);
  const RID result = original<FnCreate>(kCanvasCreate)(self);
  log_entry(&g_canvas_creates, rids(result.id));
  if (streaming()) {
    mirror().canvas_create(result.id, current_frame());
  }
  return result;
}

void hook_set_parent(void *self, RID item, RID parent) {
  OffmainGuard inflight;

  bump(kSetParent);
  log_entry(&g_set_parents, rids(item.id, parent.id));
  if (streaming()) {
    mirror().set_parent(item.id, parent.id, current_frame());
  }
  original<FnSetMaterial>(kSetParent)(self, item, parent);
}

void hook_set_visible(void *self, RID item, bool visible) {
  OffmainGuard inflight;

  bump(kSetVisible);
  log_entry(&g_set_visibles, item_value(item, visible ? 1 : 0));
  if (streaming()) {
    mirror().set_visible(item.id, visible, current_frame());
  }
  original<FnRidBool>(kSetVisible)(self, item, visible);
}

void hook_set_clip(void *self, RID item, bool clip) {
  OffmainGuard inflight;

  bump(kSetClip);
  log_entry(&g_set_clips, item_value(item, clip ? 1 : 0));
  if (streaming()) {
    mirror().set_clip(item.id, clip, current_frame());
  }
  original<FnRidBool>(kSetClip)(self, item, clip);
}

// --- CG1: the two back-buffer setters (render-stream-10.md "Capture") ------------------------
//
// Conditional: installed only under GRC_STREAM_VERSION=10 (hooks_plan), so every /2-/9 session,
// plan and counters.json is what it was. Each passes the call through first, then sets the item's
// mirror state as the engine does (renderer_canvas_cull.cpp:1871-1886, :2015-2033). A canvas group
// mode outside 0-3 cannot come from scene code (canvas_item.cpp:1690); it passes through, leaves
// the mirror unchanged and is counted in counters.json `captured.canvas_group_mode_invalid`.

std::atomic<uint64_t> g_canvas_group_mode_invalid{0};

void hook_set_canvas_group_mode(void *self, RID item, int32_t mode, float clear_margin,
                                bool fit_empty, float fit_margin, bool blur_mipmaps) {
  OffmainGuard inflight;

  bump(kSetCanvasGroupMode);
  original<FnSetCanvasGroupMode>(kSetCanvasGroupMode)(self, item, mode, clear_margin, fit_empty,
                                                      fit_margin, blur_mipmaps);
  if (mode < 0 || mode > 3) {
    g_canvas_group_mode_invalid.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (streaming()) {
    mirror().set_canvas_group_mode(item.id, mode, clear_margin, fit_empty, fit_margin,
                                   blur_mipmaps, current_frame());
  }
}

void hook_set_copy_to_backbuffer(void *self, RID item, bool enable, const Rect2 *rect) {
  OffmainGuard inflight;

  bump(kSetCopyToBackbuffer);
  original<FnSetCustomRect>(kSetCopyToBackbuffer)(self, item, enable, rect);
  if (streaming()) {
    const rs2::Rect4 wire = rect != nullptr ? to_rect(*rect) : rs2::kZeroRect;
    mirror().set_copy_to_backbuffer(item.id, enable, wire, current_frame());
  }
}

// --- UIT: canvas_item_set_use_identity_transform (render-stream-11.md "As built (UIT)") -------
//
// Conditional like PM1's hooks (/11 only). A global-coordinate CPUParticles2D sends true
// (cpu_particles_2d.cpp:115 through canvas_item.cpp:1072-1088): its item then draws with the
// canvas transform alone, while its children keep the composed one (renderer_canvas_cull.cpp:257,
// :330-333, :373-377). The call passes through first, then the mirror takes the flag.

void hook_set_use_identity_transform(void *self, RID item, bool enable) {
  OffmainGuard inflight;

  bump(kSetUseIdentityTransform);
  original<FnRidBool>(kSetUseIdentityTransform)(self, item, enable);
  if (streaming()) {
    mirror().set_use_identity_transform(item.id, enable, current_frame());
  }
}

// --- P3-CK: RenderingServer::draw, the shader clock's source (render-stream-10.md "Shader time")
//
// Conditional like CG1's setters (/10 only). GLES3's TIME adds exactly this call's frame_step
// (rendering_server_default.cpp:68-69 -> rasterizer_gles3.cpp:97-107), whoever calls it: the main
// loop's unclamped scaled step (main.cpp:4825-4829) or a script's RenderingServer.force_draw. The
// engine refuses a call off the main thread before drawing (rendering_server_default.cpp:420), so
// only a main-thread call reaches the clock.

// --- render-stream-15.md "Size override" -------------------------------------------------------
//
// CompressedTexture2D::load calls texture_set_size_override after every create or replace with the
// size it imported (compressed_texture.cpp load), usually the stored size; a block-compressed image
// padded to a multiple of 4 is drawn at the smaller one. The registry keeps it for a texture that a
// late arm adopts (also in standby); the mirror carries it at /15. Conditional: /15 only.

// An adopted texture's logical size from before the arm (or before its adoption), as the
// registry kept it. Under g_texture_order, right after the mirror adopted `rid`.
void adopt_size_override(uint64_t rid) {
  if (!g_size_override_hooked || !rs::registry_on()) return;
  rs::RegistryTextureRecord record;
  std::uint32_t width = 0, height = 0;
  if (rs::registry_texture(rid, &record) && record.override_w != 0) {
    width = record.override_w;
    height = record.override_h;
  } else if (!rs::registry_texture_size_override(rid, &width, &height)) return;
  mirror().texture_set_size_override(rid, width, height, current_frame(), false);
}

void hook_texture_set_size_override(void *self, RID texture, int width, int height) {
  OffmainGuard inflight;

  if (reload_work() && reload_temp(texture.id)) {
    original<FnTextureSetSizeOverride>(kTextureSetSizeOverride)(self, texture, width, height);
    return;
  }
  bump(kTextureSetSizeOverride);
  if (rs::registry_on()) {
    rs::registry_note_texture_size_override(texture.id, width, height);
  }
  original<FnTextureSetSizeOverride>(kTextureSetSizeOverride)(self, texture, width, height);
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming() && !omitted("texture_set_size_override")) {
      mirror().texture_set_size_override(texture.id, width, height, current_frame());
    }
  }
}

// --- VS2: family `viewport` (viewport-surfaces-design.md Q3a, Q3b) ------------------------------
//
// Every thunk counts (bump, first), passes the call through, then taps the mirror while streaming;
// the mirror ignores every viewport tap unless viewports are live (rs_mirror.h set_viewports), so a
// session below /16 is what it was. The registry records the two new kinds only when viewports are
// live, standby included (rs_standby.cpp installs the four recording slots), so a late arm knows
// the pre-arm viewports and proxies without reading them back. The texture-identity taps (the
// viewport's own texture entry, the proxies) hold g_texture_order with the usual re-check.

bool viewports_record() {
  return g_viewports_live.load(std::memory_order_relaxed) && rs::registry_on();
}

// "Hooks layer adjacency": the last viewport_get_texture on this thread, consumed (cleared) by the
// next texture_proxy_create/_update on it. Viewport's constructor makes its default ViewportTexture
// as viewport_get_texture(V) immediately followed by texture_proxy_create(that result); on the dummy
// renderer the result is RID(), so this adjacency is the only way to bind it headless.
struct PendingViewportTexture {
  uint64_t viewport = 0;
  uint64_t rt = 0;
  uint64_t seq = 0;
};
thread_local PendingViewportTexture t_vp_pending GRC_INITIAL_EXEC_TLS;

// Called right after bump(), so t_hook_seq is this hook's own sequence number.
uint64_t take_adjacent_viewport(uint64_t base) {
  const PendingViewportTexture pending = t_vp_pending;
  t_vp_pending = PendingViewportTexture();
  if (g_viewport_no_adjacency || pending.viewport == 0) return 0;
  return pending.seq + 1 == t_hook_seq && pending.rt == base ? pending.viewport : 0;
}

RID hook_texture_proxy_create(void *self, RID base) {
  OffmainGuard inflight;

  bump(kTextureProxyCreate);
  const uint64_t adjacent = take_adjacent_viewport(base.id);
  const RID result = original<FnRidToRid>(kTextureProxyCreate)(self, base);
  if (viewports_record()) {
    rs::registry_note_proxy_create(result.id, base.id, adjacent);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming()) {
      mirror().texture_proxy_create(result.id, base.id, adjacent, current_frame());
      if (g_viewports_live.load(std::memory_order_relaxed)) {  // a log id where the mirror mints one
        resources().texture_proxy_create(tap_context(), result.id, base.id, adjacent,
                                         omitted("texture_proxy_create"));
      }
    }
  }
  return result;
}

void hook_texture_proxy_update(void *self, RID proxy, RID base) {
  OffmainGuard inflight;

  bump(kTextureProxyUpdate);
  const uint64_t adjacent = take_adjacent_viewport(base.id);
  original<FnSetMaterial>(kTextureProxyUpdate)(self, proxy, base);
  if (viewports_record()) {
    rs::registry_note_proxy_update(proxy.id, base.id, adjacent);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming()) {
      mirror().texture_proxy_update(proxy.id, base.id, adjacent, current_frame());
      if (g_viewports_live.load(std::memory_order_relaxed)) {
        resources().texture_proxy_update(tap_context(), proxy.id, base.id, adjacent,
                                         omitted("texture_proxy_update"));
      }
    }
  }
}

RID hook_viewport_create(void *self) {
  OffmainGuard inflight;

  bump(kViewportCreate);
  const RID result = original<FnCreate>(kViewportCreate)(self);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    registry_create(result.id, rs::RegistryKind::Viewport);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming()) {
      mirror().viewport_create(result.id, current_frame());
      if (g_viewports_live.load(std::memory_order_relaxed)) {
        resources().viewport_create(tap_context(), result.id, omitted("viewport_create"));
      }
    }
  }
  return result;
}

RID hook_viewport_get_texture(void *self, RID viewport) {
  OffmainGuard inflight;

  bump(kViewportGetTexture);
  const RID result = original<FnRidToRid>(kViewportGetTexture)(self, viewport);
  t_vp_pending = PendingViewportTexture{viewport.id, result.id, t_hook_seq};
  if (viewports_record()) {
    rs::registry_note_viewport_texture(viewport.id, result.id);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming()) {
      mirror().viewport_get_texture(viewport.id, result.id, current_frame());
      if (g_viewports_live.load(std::memory_order_relaxed)) {
        resources().viewport_get_texture(tap_context(), viewport.id, result.id,
                                         omitted("viewport_get_texture"));
      }
    }
  }
  return result;
}

void hook_viewport_set_size(void *self, RID viewport, int width, int height) {
  OffmainGuard inflight;

  bump(kViewportSetSize);
  original<FnViewportSetSize>(kViewportSetSize)(self, viewport, width, height);
  if (streaming()) {
    mirror().viewport_set_size(viewport.id, width, height, current_frame());
  }
}

void hook_viewport_set_active(void *self, RID viewport, bool active) {
  OffmainGuard inflight;

  bump(kViewportSetActive);
  original<FnRidBool>(kViewportSetActive)(self, viewport, active);
  if (streaming()) {
    mirror().viewport_set_active(viewport.id, active, current_frame());
  }
}

void hook_viewport_set_parent_viewport(void *self, RID viewport, RID parent) {
  OffmainGuard inflight;

  bump(kViewportSetParentViewport);
  original<FnSetMaterial>(kViewportSetParentViewport)(self, viewport, parent);
  if (streaming()) {
    mirror().viewport_set_parent_viewport(viewport.id, parent.id, current_frame());
  }
}

void hook_viewport_set_canvas_cull_mask(void *self, RID viewport, uint32_t mask) {
  OffmainGuard inflight;

  bump(kViewportSetCanvasCullMask);
  original<FnRidU32>(kViewportSetCanvasCullMask)(self, viewport, mask);
  if (streaming()) {
    mirror().viewport_set_canvas_cull_mask(viewport.id, mask, current_frame());
  }
}

void hook_viewport_set_update_mode(void *self, RID viewport, int32_t mode) {
  OffmainGuard inflight;

  bump(kViewportSetUpdateMode);
  original<FnRidEnum>(kViewportSetUpdateMode)(self, viewport, mode);
  if (streaming()) {
    mirror().viewport_set_update_mode(viewport.id, mode, current_frame());
  }
}

void hook_viewport_set_clear_mode(void *self, RID viewport, int32_t mode) {
  OffmainGuard inflight;

  bump(kViewportSetClearMode);
  original<FnRidEnum>(kViewportSetClearMode)(self, viewport, mode);
  if (streaming()) {
    mirror().viewport_set_clear_mode(viewport.id, mode, current_frame());
  }
}

void hook_viewport_set_disable_3d(void *self, RID viewport, bool disable) {
  OffmainGuard inflight;

  bump(kViewportSetDisable3d);
  original<FnRidBool>(kViewportSetDisable3d)(self, viewport, disable);
  if (streaming()) {
    mirror().viewport_set_disable_3d(viewport.id, disable, current_frame());
  }
}

void hook_viewport_set_disable_2d(void *self, RID viewport, bool disable) {
  OffmainGuard inflight;

  bump(kViewportSetDisable2d);
  original<FnRidBool>(kViewportSetDisable2d)(self, viewport, disable);
  if (streaming()) {
    mirror().viewport_set_disable_2d(viewport.id, disable, current_frame());
  }
}

void hook_viewport_attach_camera(void *self, RID viewport, RID camera) {
  OffmainGuard inflight;

  bump(kViewportAttachCamera);
  original<FnSetMaterial>(kViewportAttachCamera)(self, viewport, camera);
  if (streaming()) {
    mirror().viewport_attach_camera(viewport.id, camera.id, current_frame());
  }
}

void hook_viewport_set_scenario(void *self, RID viewport, RID scenario) {
  OffmainGuard inflight;

  bump(kViewportSetScenario);
  original<FnSetMaterial>(kViewportSetScenario)(self, viewport, scenario);
  if (streaming()) {
    mirror().viewport_set_scenario(viewport.id, scenario.id, current_frame());
  }
}

void hook_viewport_set_transparent_background(void *self, RID viewport, bool enabled) {
  OffmainGuard inflight;

  bump(kViewportSetTransparentBackground);
  original<FnRidBool>(kViewportSetTransparentBackground)(self, viewport, enabled);
  if (streaming()) {
    mirror().viewport_set_transparent_background(viewport.id, enabled, current_frame());
  }
}

void hook_viewport_set_use_hdr_2d(void *self, RID viewport, bool use_hdr) {
  OffmainGuard inflight;

  bump(kViewportSetUseHdr2d);
  original<FnRidBool>(kViewportSetUseHdr2d)(self, viewport, use_hdr);
  if (streaming()) {
    mirror().viewport_set_use_hdr_2d(viewport.id, use_hdr, current_frame());
  }
}

void hook_viewport_set_snap_2d_transforms_to_pixel(void *self, RID viewport, bool enabled) {
  OffmainGuard inflight;

  bump(kViewportSetSnap2dTransformsToPixel);
  original<FnRidBool>(kViewportSetSnap2dTransformsToPixel)(self, viewport, enabled);
  if (streaming()) {
    mirror().viewport_set_snap_2d_transforms(viewport.id, enabled, current_frame());
  }
}

void hook_viewport_set_snap_2d_vertices_to_pixel(void *self, RID viewport, bool enabled) {
  OffmainGuard inflight;

  bump(kViewportSetSnap2dVerticesToPixel);
  original<FnRidBool>(kViewportSetSnap2dVerticesToPixel)(self, viewport, enabled);
  if (streaming()) {
    mirror().viewport_set_snap_2d_vertices(viewport.id, enabled, current_frame());
  }
}

void hook_viewport_set_msaa_2d(void *self, RID viewport, int32_t msaa) {
  OffmainGuard inflight;

  bump(kViewportSetMsaa2d);
  original<FnRidEnum>(kViewportSetMsaa2d)(self, viewport, msaa);
  if (streaming()) {
    mirror().viewport_set_msaa_2d(viewport.id, msaa, current_frame());
  }
}

// VS2 (D9): which scenario each 3D instance is in, kept while viewports are live, standby
// included, so an arm can tell whether a pre-arm viewport's world holds 3D content. A headless
// host cannot answer that from the server (instances_cull_aabb reads AABBs only a draw updates).
std::mutex g_scenario_mutex;
std::unordered_map<uint64_t, uint64_t> g_instance_scenario;    // instance -> scenario
std::unordered_map<uint64_t, uint32_t> g_scenario_instances;   // scenario -> instance count

void scenario_note(uint64_t instance, uint64_t scenario) {
  std::lock_guard<std::mutex> lock(g_scenario_mutex);
  const auto it = g_instance_scenario.find(instance);
  if (it != g_instance_scenario.end()) {
    auto count = g_scenario_instances.find(it->second);
    if (count != g_scenario_instances.end() && --count->second == 0) g_scenario_instances.erase(count);
    g_instance_scenario.erase(it);
  }
  if (instance != 0 && scenario != 0) {
    g_instance_scenario[instance] = scenario;
    ++g_scenario_instances[scenario];
  }
}

void hook_instance_set_scenario(void *self, RID instance, RID scenario) {
  OffmainGuard inflight;

  bump(kInstanceSetScenario);
  original<FnSetMaterial>(kInstanceSetScenario)(self, instance, scenario);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    scenario_note(instance.id, scenario.id);
  }
  if (streaming()) {
    mirror().instance_set_scenario(instance.id, scenario.id, current_frame());
  }
}

void hook_draw(void *self, bool swap_buffers, double frame_step) {
  OffmainGuard inflight;

  bump(kDraw);
  if (std::this_thread::get_id() == g_main_thread) {
    rs::shader_clock_draw(frame_step);
  }
  original<FnDraw>(kDraw)(self, swap_buffers, frame_step);
}

// --- PM1: the twelve multimesh hooks (render-stream-11.md "As built (PM1): decisions") -------
//
// Conditional like CG1's setters: planned only under GRC_STREAM_VERSION=11 (hooks_plan), so every
// /2-/10 session, plan and counters.json is what it was. Each passes the call through first, then
// records it in the mirror (the GLES3 shadow, rs_mirror.h "multimeshes") and, with a stream's hook
// log open, writes its `kind: "multimesh"` line (rule 12) with the mirror's verdict. counters.json
// counts every call (`counts`) and, under `captured.multimesh`, how many the mirror saw, accepted
// and changed (`mm-hook-census`).

#if SCENEWIRE_DEV_PATHS
const char *hook_name(HookId id);

void mm_record(HookId id, uint64_t rid, const rs::Mirror::MultimeshCall &r,
               const rs::MultimeshArgs &args) {
  g_mm_seen[id].fetch_add(1, std::memory_order_relaxed);
  if (r.accepted && !r.omitted) {
    g_mm_accepted[id].fetch_add(1, std::memory_order_relaxed);
  }
  if (r.changed) {
    g_mm_changed[id].fetch_add(1, std::memory_order_relaxed);
  }
  resources().multimesh_call(tap_context(), hook_name(id), rid, r.id, r.accepted, r.version, args,
                             r.omitted);
}

bool mm_logging() { return log_active(); }
#endif

RID hook_multimesh_create(void *self) {
  OffmainGuard inflight;

  bump(kMultimeshCreate);
  const RID result = original<FnCreate>(kMultimeshCreate)(self);
  registry_create(result.id, rs::RegistryKind::Multimesh);
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return result;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r = mirror().multimesh_create(result.id, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshCreate, result.id, r, rs::MultimeshArgs());
    }
#endif
  }
  return result;
}

void hook_multimesh_allocate_data(void *self, RID multimesh, int instances, int32_t format,
                                  bool colors, bool custom, bool indirect) {
  OffmainGuard inflight;

  bump(kMultimeshAllocateData);
  original<FnMultimeshAllocateData>(kMultimeshAllocateData)(self, multimesh, instances, format,
                                                            colors, custom, indirect);
  if (rs::registry_on()) {  // LAR2: the allocation RenderingServer has no getter for
    rs::registry_note_multimesh_allocate(multimesh.id, instances, format, colors, custom, indirect);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r = mirror().multimesh_allocate_data(
        multimesh.id, instances, format, colors, custom, indirect, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshAllocateData, multimesh.id, r,
                rs::MultimeshArgs()
                    .i64("instances", instances)
                    .i64("format", format)
                    .boolean("colors", colors)
                    .boolean("custom", custom)
                    .boolean("indirect", indirect));
    }
#endif
  }
}

void hook_multimesh_set_mesh(void *self, RID multimesh, RID mesh) {
  OffmainGuard inflight;

  bump(kMultimeshSetMesh);
  rs::materialize(mesh.id, rs::RefKind::Mesh);  // G8r: a pre-arm mesh is adopted at first reference
  original<FnSetMaterial>(kMultimeshSetMesh)(self, multimesh, mesh);
  if (rs::registry_on()) {
    rs::registry_note_multimesh_mesh(multimesh.id, mesh.id);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_set_mesh(multimesh.id, mesh.id, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetMesh, multimesh.id, r, rs::MultimeshArgs().rid("mesh", mesh.id));
    }
#endif
  }
}

void hook_multimesh_instance_set_transform(void *self, RID multimesh, int index,
                                           const Transform3D *transform) {
  OffmainGuard inflight;

  bump(kMultimeshInstanceSetTransform);
  original<FnMultimeshSetTransform>(kMultimeshInstanceSetTransform)(self, multimesh, index,
                                                                    transform);
  if (rs::registry_on()) {  // LAR2: the dummy drops instance setters (design O3)
    rs::registry_note_multimesh_instance_edit(multimesh.id);
  }
  if (streaming() && transform != nullptr) {
    // set_buffer's 3d layout (mesh_storage.cpp:1751-1762): each basis row, then its origin.
    const float *b = transform->basis;
    const std::array<float, 12> t = {b[0], b[1], b[2], transform->origin.x,
                                     b[3], b[4], b[5], transform->origin.y,
                                     b[6], b[7], b[8], transform->origin.z};
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_instance_set_transform(multimesh.id, index, t, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshInstanceSetTransform, multimesh.id, r,
                rs::MultimeshArgs().i64("index", index).floats("transform", t.data(), t.size()));
    }
#endif
  }
}

void hook_multimesh_instance_set_transform_2d(void *self, RID multimesh, int index,
                                              const Transform2D *transform) {
  OffmainGuard inflight;

  bump(kMultimeshInstanceSetTransform2d);
  original<FnMultimeshSetTransform2d>(kMultimeshInstanceSetTransform2d)(self, multimesh, index,
                                                                        transform);
  if (rs::registry_on()) {  // LAR2: the dummy drops instance setters (design O3)
    rs::registry_note_multimesh_instance_edit(multimesh.id);
  }
  if (streaming() && transform != nullptr) {
    const rs2::Xform t = to_xform(*transform);
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_instance_set_transform_2d(multimesh.id, index, t, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshInstanceSetTransform2d, multimesh.id, r,
                rs::MultimeshArgs().i64("index", index).floats("transform", t.data(), t.size()));
    }
#endif
  }
}

void hook_multimesh_instance_set_color(void *self, RID multimesh, int index, const Color *color) {
  OffmainGuard inflight;

  bump(kMultimeshInstanceSetColor);
  original<FnMultimeshSetColor>(kMultimeshInstanceSetColor)(self, multimesh, index, color);
  if (rs::registry_on()) {  // LAR2: the dummy drops instance setters (design O3)
    rs::registry_note_multimesh_instance_edit(multimesh.id);
  }
  if (streaming() && color != nullptr) {
    const rs2::Color4 c = to_color(*color);
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_instance_set_color(multimesh.id, index, c, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshInstanceSetColor, multimesh.id, r,
                rs::MultimeshArgs().i64("index", index).floats("color", c.data(), c.size()));
    }
#endif
  }
}

void hook_multimesh_instance_set_custom_data(void *self, RID multimesh, int index,
                                             const Color *color) {
  OffmainGuard inflight;

  bump(kMultimeshInstanceSetCustomData);
  original<FnMultimeshSetColor>(kMultimeshInstanceSetCustomData)(self, multimesh, index, color);
  if (rs::registry_on()) {  // LAR2: the dummy drops instance setters (design O3)
    rs::registry_note_multimesh_instance_edit(multimesh.id);
  }
  if (streaming() && color != nullptr) {
    const rs2::Color4 c = to_color(*color);
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_instance_set_custom_data(multimesh.id, index, c, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshInstanceSetCustomData, multimesh.id, r,
                rs::MultimeshArgs().i64("index", index).floats("color", c.data(), c.size()));
    }
#endif
  }
}

void hook_multimesh_set_custom_aabb(void *self, RID multimesh, const AABB *aabb) {
  OffmainGuard inflight;

  bump(kMultimeshSetCustomAabb);
  original<FnMeshSetCustomAabb>(kMultimeshSetCustomAabb)(self, multimesh, aabb);
  if (rs::registry_on() && aabb != nullptr) {
    rs::registry_note_multimesh_custom_aabb(
        multimesh.id, {aabb->position.x, aabb->position.y, aabb->position.z, aabb->size.x,
                       aabb->size.y, aabb->size.z});
  }
  if (streaming() && aabb != nullptr) {
    const std::array<float, 6> a = {aabb->position.x, aabb->position.y, aabb->position.z,
                                    aabb->size.x,     aabb->size.y,     aabb->size.z};
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_set_custom_aabb(multimesh.id, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetCustomAabb, multimesh.id, r,
                rs::MultimeshArgs().floats("aabb", a.data(), a.size()));
    }
#endif
  }
}

void hook_multimesh_set_buffer(void *self, RID multimesh, const Vector<float> *buffer) {
  OffmainGuard inflight;

  bump(kMultimeshSetBuffer);
  original<FnMultimeshSetBuffer>(kMultimeshSetBuffer)(self, multimesh, buffer);
  if (rs::registry_on()) {
    const int64_t n = buffer != nullptr ? buffer->size() : 0;
    rs::registry_note_multimesh_buffer(multimesh.id, static_cast<std::size_t>(n > 0 ? n : 0));
  }
  if (streaming()) {
    // The two-word Vector ABI (abi.h): CoW-shared, so a later caller write cannot change it.
    const int64_t n = buffer != nullptr ? buffer->size() : 0;
    const float *data = buffer != nullptr ? buffer->ptr() : nullptr;
    const std::size_t count = static_cast<std::size_t>(n > 0 ? n : 0);
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_set_buffer(multimesh.id, data, count, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetBuffer, multimesh.id, r,
                rs::MultimeshArgs().buffer("floats", "sha256", data, count));
    }
#endif
  }
}

void hook_multimesh_set_buffer_interpolated(void *self, RID multimesh, const Vector<float> *curr,
                                            const Vector<float> *prev) {
  OffmainGuard inflight;

  bump(kMultimeshSetBufferInterpolated);
  original<FnMultimeshSetBufferInterpolated>(kMultimeshSetBufferInterpolated)(self, multimesh,
                                                                              curr, prev);
  if (rs::registry_on()) {
    const int64_t n = curr != nullptr ? curr->size() : 0;
    rs::registry_note_multimesh_buffer(multimesh.id, static_cast<std::size_t>(n > 0 ? n : 0));
  }
  if (streaming()) {
    const int64_t n = curr != nullptr ? curr->size() : 0;
    const int64_t pn = prev != nullptr ? prev->size() : 0;
    const float *data = curr != nullptr ? curr->ptr() : nullptr;
#if SCENEWIRE_DEV_PATHS
    const float *prev_data = prev != nullptr ? prev->ptr() : nullptr;
#endif
    const std::size_t count = static_cast<std::size_t>(n > 0 ? n : 0);
    const std::size_t prev_count = static_cast<std::size_t>(pn > 0 ? pn : 0);
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r = mirror().multimesh_set_buffer_interpolated(
        multimesh.id, data, count, prev_count, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetBufferInterpolated, multimesh.id, r,
                rs::MultimeshArgs()
                    .buffer("floats", "sha256", data, count)
                    .buffer("prev_floats", "prev_sha256", prev_data, prev_count));
    }
#endif
  }
}

void hook_multimesh_set_physics_interpolated(void *self, RID multimesh, bool interpolated) {
  OffmainGuard inflight;

  bump(kMultimeshSetPhysicsInterpolated);
  original<FnRidBool>(kMultimeshSetPhysicsInterpolated)(self, multimesh, interpolated);
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_set_physics_interpolated(multimesh.id, interpolated, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetPhysicsInterpolated, multimesh.id, r,
                rs::MultimeshArgs().boolean("interpolated", interpolated));
    }
#endif
  }
}

void hook_multimesh_set_visible_instances(void *self, RID multimesh, int visible) {
  OffmainGuard inflight;

  bump(kMultimeshSetVisibleInstances);
  original<FnRidInt>(kMultimeshSetVisibleInstances)(self, multimesh, visible);
  if (rs::registry_on()) {
    rs::registry_note_multimesh_visible(multimesh.id, visible);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_set_visible_instances(multimesh.id, visible, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetVisibleInstances, multimesh.id, r,
                rs::MultimeshArgs().i64("visible", visible));
    }
#endif
  }
}

// --- PM5: the 33 particles hooks (render-stream-12.md "Calibration", "Hook log and counters") --
//
// Conditional like PM1's: planned only under GRC_STREAM_VERSION=12 (hooks_plan). Each passes the
// call through first (particles_create: then the RID shim), then records it in the mirror and,
// with a stream's hook log open, writes its `kind: "particles"` line with the mirror's verdict.
// counters.json counts every call (`counts`) and, under `captured.particles`, how many the mirror
// saw, accepted and changed.

using PtOp = rs::Mirror::ParticlesOp;

std::array<float, 12> xform3_floats(const Transform3D &t) {
  // The wire's Transform3D order: basis.rows[0..2] (xyz each), then origin.
  const float *b = t.basis;
  return {b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], t.origin.x, t.origin.y,
          t.origin.z};
}

#if SCENEWIRE_DEV_PATHS
void pt_record(HookId id, uint64_t rid, const rs::Mirror::ParticlesCall &r,
               const rs::MultimeshArgs &args, const char *call = nullptr) {
  g_pt_seen[id].fetch_add(1, std::memory_order_relaxed);
  if (r.accepted && !r.omitted) {
    g_pt_accepted[id].fetch_add(1, std::memory_order_relaxed);
  }
  if (r.changed) {
    g_pt_changed[id].fetch_add(1, std::memory_order_relaxed);
  }
  if (log_active()) {
    resources().particles_call(tap_context(), call != nullptr ? call : hook_name(id), rid, r.id,
                               r.accepted, r.version, args, r.omitted);
  }
}
#endif

// a particles setter the mirror taps, recorded in the
// registry's form (RegistryParticlesOp), armed or not. Only when registry_on(). The float slots are
// the mirror's own (Mirror::particles_float_slots); the events (restart, emit, request_process)
// are simulation state and record nothing.
void registry_particles(uint64_t rid, PtOp op, const rs::Mirror::ParticlesArgs &a) {
  using R = rs::RegistryParticlesOp;
  R r = R::Mode;
  switch (op) {
  case PtOp::SetMode: r = R::Mode; break;
  case PtOp::SetEmitting: r = R::Emitting; break;
  case PtOp::SetAmount: r = R::Amount; break;
  case PtOp::SetOneShot: r = R::OneShot; break;
  case PtOp::SetUseLocalCoordinates: r = R::Local; break;
  case PtOp::SetFixedFps: r = R::FixedFps; break;
  case PtOp::SetInterpolate: r = R::Interpolate; break;
  case PtOp::SetFractionalDelta: r = R::FractionalDelta; break;
  case PtOp::SetTransformAlign: r = R::TransformAlign; break;
  case PtOp::SetDrawOrder: r = R::DrawOrder; break;
  case PtOp::SetSeed: r = R::Seed; break;
  case PtOp::SetProcessMaterial: r = R::ProcessMaterial; break;
  case PtOp::SetSubemitter: r = R::Subemitter; break;
  case PtOp::SetDrawPasses: r = R::DrawPasses; break;
  case PtOp::SetDrawPassMesh: r = R::DrawPassMesh; break;
  case PtOp::SetTrails:
    rs::registry_note_particles(rid, R::Trails, a.i, 0, a.f.data(), a.f.size());
    return;
  case PtOp::SetTrailBindPoses:
    rs::registry_note_particles(rid, R::TrailBindPoses, 0, 0, a.f.data(), a.f.size());
    return;
  default: {
    std::size_t at = 0;
    std::size_t count = 0;
    if (rs::Mirror::particles_float_slots(op, &at, &count) && a.f.size() >= count) {
      rs::registry_note_particles(rid, R::Floats, static_cast<int64_t>(at), 0, a.f.data(), count);
    }
    return;
  }
  }
  rs::registry_note_particles(rid, r, a.i, a.rid, nullptr, 0);
}

// One setter: forward, then the registry (LAR5), the mirror and the log line.
#if SCENEWIRE_DEV_PATHS
#define GRC_PARTICLES_LOG_ARGS(...) , __VA_ARGS__
#else
#define GRC_PARTICLES_LOG_ARGS(...)
#endif

void pt_tap([[maybe_unused]] HookId id, RID particles, PtOp op,
            const rs::Mirror::ParticlesArgs &args
                GRC_PARTICLES_LOG_ARGS(const rs::MultimeshArgs &log_args)) {
  if (rs::registry_on()) {
    registry_particles(particles.id, op, args);
  }
  if (!streaming()) {
    return;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;  // LS3: re-checked under the order lock
  [[maybe_unused]] const rs::Mirror::ParticlesCall r = mirror().particles_call(particles.id, op, args,
                                                              current_frame());
#if SCENEWIRE_DEV_PATHS
  pt_record(id, particles.id, r, log_args);
#endif
}

rs::Mirror::ParticlesArgs pt_int(int64_t v) {
  rs::Mirror::ParticlesArgs a;
  a.i = v;
  return a;
}

rs::Mirror::ParticlesArgs pt_floats(const float *v, std::size_t n) {
  rs::Mirror::ParticlesArgs a;
  a.f.assign(v, v + n);
  return a;
}

RID hook_particles_create(void *self) {
  OffmainGuard inflight;

  bump(kParticlesCreate);
  const RID engine = original<FnCreate>(kParticlesCreate)(self);
  // The headless RID shim (rs_particles_shim.h): a RID() result becomes a private RID.
  RID result = engine;
  result.id = rs::particles_shim().on_create(engine.id);
  registry_create(result.id, rs::RegistryKind::Particles);
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return result;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r = mirror().particles_create(result.id, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesCreate, result.id, r, rs::MultimeshArgs());
#endif
  }
  return result;
}

void hook_particles_set_mode(void *self, RID p, int32_t mode) {
  OffmainGuard inflight;

  bump(kParticlesSetMode);
  original<FnRidEnum>(kParticlesSetMode)(self, p, mode);
  pt_tap(kParticlesSetMode, p, PtOp::SetMode, pt_int(mode)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("mode", mode)));
}

void hook_particles_set_emitting(void *self, RID p, bool enable) {
  OffmainGuard inflight;

  bump(kParticlesSetEmitting);
  original<FnRidBool>(kParticlesSetEmitting)(self, p, enable);
  pt_tap(kParticlesSetEmitting, p, PtOp::SetEmitting, pt_int(enable ? 1 : 0)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("enable", enable)));
}

void hook_particles_set_amount(void *self, RID p, int amount) {
  OffmainGuard inflight;

  bump(kParticlesSetAmount);
  original<FnRidInt>(kParticlesSetAmount)(self, p, amount);
  pt_tap(kParticlesSetAmount, p, PtOp::SetAmount, pt_int(amount)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("amount", amount)));
}

void hook_particles_set_amount_ratio(void *self, RID p, float ratio) {
  OffmainGuard inflight;

  bump(kParticlesSetAmountRatio);
  original<FnRidFloat>(kParticlesSetAmountRatio)(self, p, ratio);
  pt_tap(kParticlesSetAmountRatio, p, PtOp::SetAmountRatio, pt_floats(&ratio, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("amount_ratio", ratio)));
}

void hook_particles_set_lifetime(void *self, RID p, double lifetime) {
  OffmainGuard inflight;

  bump(kParticlesSetLifetime);
  original<FnRidDouble>(kParticlesSetLifetime)(self, p, lifetime);
  const float f = static_cast<float>(lifetime);  // the wire's float32 rounding (to nearest)
  pt_tap(kParticlesSetLifetime, p, PtOp::SetLifetime, pt_floats(&f, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("lifetime", f)));
}

void hook_particles_set_one_shot(void *self, RID p, bool one_shot) {
  OffmainGuard inflight;

  bump(kParticlesSetOneShot);
  original<FnRidBool>(kParticlesSetOneShot)(self, p, one_shot);
  pt_tap(kParticlesSetOneShot, p, PtOp::SetOneShot, pt_int(one_shot ? 1 : 0)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("one_shot", one_shot)));
}

void hook_particles_set_pre_process_time(void *self, RID p, double time) {
  OffmainGuard inflight;

  bump(kParticlesSetPreProcessTime);
  original<FnRidDouble>(kParticlesSetPreProcessTime)(self, p, time);
  const float f = static_cast<float>(time);
  pt_tap(kParticlesSetPreProcessTime, p, PtOp::SetPreProcessTime, pt_floats(&f, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("time", f)));
}

void hook_particles_request_process_time(void *self, RID p, float time) {
  OffmainGuard inflight;

  bump(kParticlesRequestProcessTime);
  original<FnRidFloat>(kParticlesRequestProcessTime)(self, p, time);
  pt_tap(kParticlesRequestProcessTime, p, PtOp::RequestProcessTime, pt_floats(&time, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("request_process_time", time)));
}

void hook_particles_set_explosiveness_ratio(void *self, RID p, float ratio) {
  OffmainGuard inflight;

  bump(kParticlesSetExplosivenessRatio);
  original<FnRidFloat>(kParticlesSetExplosivenessRatio)(self, p, ratio);
  pt_tap(kParticlesSetExplosivenessRatio, p, PtOp::SetExplosivenessRatio, pt_floats(&ratio, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("ratio", ratio)));
}

void hook_particles_set_randomness_ratio(void *self, RID p, float ratio) {
  OffmainGuard inflight;

  bump(kParticlesSetRandomnessRatio);
  original<FnRidFloat>(kParticlesSetRandomnessRatio)(self, p, ratio);
  pt_tap(kParticlesSetRandomnessRatio, p, PtOp::SetRandomnessRatio, pt_floats(&ratio, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("ratio", ratio)));
}

void hook_particles_set_custom_aabb(void *self, RID p, const AABB *aabb) {
  OffmainGuard inflight;

  bump(kParticlesSetCustomAabb);
  original<FnMeshSetCustomAabb>(kParticlesSetCustomAabb)(self, p, aabb);
  if (aabb != nullptr) {
    const float a[6] = {aabb->position.x, aabb->position.y, aabb->position.z,
                        aabb->size.x,     aabb->size.y,     aabb->size.z};
    pt_tap(kParticlesSetCustomAabb, p, PtOp::SetCustomAabb, pt_floats(a, 6)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().floats("aabb", a, 6)));
  }
}

void hook_particles_set_speed_scale(void *self, RID p, double scale) {
  OffmainGuard inflight;

  bump(kParticlesSetSpeedScale);
  original<FnRidDouble>(kParticlesSetSpeedScale)(self, p, scale);
  const float f = static_cast<float>(scale);
  pt_tap(kParticlesSetSpeedScale, p, PtOp::SetSpeedScale, pt_floats(&f, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("scale", f)));
}

void hook_particles_set_use_local_coordinates(void *self, RID p, bool enable) {
  OffmainGuard inflight;

  bump(kParticlesSetUseLocalCoordinates);
  original<FnRidBool>(kParticlesSetUseLocalCoordinates)(self, p, enable);
  pt_tap(kParticlesSetUseLocalCoordinates, p, PtOp::SetUseLocalCoordinates,
         pt_int(enable ? 1 : 0)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("enable", enable)));
}

void hook_particles_set_process_material(void *self, RID p, RID material) {
  OffmainGuard inflight;

  bump(kParticlesSetProcessMaterial);
  original<FnSetMaterial>(kParticlesSetProcessMaterial)(self, p, material);
  if (rs::registry_on()) {
    rs::registry_note_particles(p.id, rs::RegistryParticlesOp::ProcessMaterial, 0, material.id,
                                nullptr, 0);  // LAR5
  }
  if (streaming()) {
    rs::Mirror::ParticlesArgs a;
    a.rid = material.id;
    // LAR5: a registered pre-arm process material is adopted before the call is recorded (the
    // reference site; never unknown-material).
    if (rs::registry_on() && material.id != 0) {
      rs::materialize(material.id, rs::RefKind::ProcessMaterial);
    }
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r =
        mirror().particles_call(p.id, PtOp::SetProcessMaterial, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesSetProcessMaterial, p.id, r,
              rs::MultimeshArgs().id("material", r.ref_id).rid("material_rid", material.id));
#endif
  }
}

void hook_particles_set_fixed_fps(void *self, RID p, int fps) {
  OffmainGuard inflight;

  bump(kParticlesSetFixedFps);
  original<FnRidInt>(kParticlesSetFixedFps)(self, p, fps);
  pt_tap(kParticlesSetFixedFps, p, PtOp::SetFixedFps, pt_int(fps)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("fps", fps)));
}

void hook_particles_set_interpolate(void *self, RID p, bool enable) {
  OffmainGuard inflight;

  bump(kParticlesSetInterpolate);
  original<FnRidBool>(kParticlesSetInterpolate)(self, p, enable);
  pt_tap(kParticlesSetInterpolate, p, PtOp::SetInterpolate, pt_int(enable ? 1 : 0)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("enable", enable)));
}

void hook_particles_set_fractional_delta(void *self, RID p, bool enable) {
  OffmainGuard inflight;

  bump(kParticlesSetFractionalDelta);
  original<FnRidBool>(kParticlesSetFractionalDelta)(self, p, enable);
  pt_tap(kParticlesSetFractionalDelta, p, PtOp::SetFractionalDelta, pt_int(enable ? 1 : 0)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("enable", enable)));
}

void hook_particles_set_collision_base_size(void *self, RID p, float size) {
  OffmainGuard inflight;

  bump(kParticlesSetCollisionBaseSize);
  original<FnRidFloat>(kParticlesSetCollisionBaseSize)(self, p, size);
  pt_tap(kParticlesSetCollisionBaseSize, p, PtOp::SetCollisionBaseSize, pt_floats(&size, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("size", size)));
}

void hook_particles_set_seed(void *self, RID p, uint32_t seed) {
  OffmainGuard inflight;

  bump(kParticlesSetSeed);
  original<FnRidU32>(kParticlesSetSeed)(self, p, seed);
  pt_tap(kParticlesSetSeed, p, PtOp::SetSeed, pt_int(seed)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("seed", seed)));
}

void hook_particles_set_transform_align(void *self, RID p, int32_t align) {
  OffmainGuard inflight;

  bump(kParticlesSetTransformAlign);
  original<FnRidEnum>(kParticlesSetTransformAlign)(self, p, align);
  pt_tap(kParticlesSetTransformAlign, p, PtOp::SetTransformAlign, pt_int(align)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("transform_align", align)));
}

void hook_particles_set_trails(void *self, RID p, bool enable, float length) {
  OffmainGuard inflight;

  bump(kParticlesSetTrails);
  original<FnParticlesSetTrails>(kParticlesSetTrails)(self, p, enable, length);
  rs::Mirror::ParticlesArgs a = pt_floats(&length, 1);
  a.i = enable ? 1 : 0;
  pt_tap(kParticlesSetTrails, p, PtOp::SetTrails, a
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("enable", enable).f32("length_sec", length)));
}

void hook_particles_set_trail_bind_poses(void *self, RID p, const Vector<Transform3D> *poses) {
  OffmainGuard inflight;

  bump(kParticlesSetTrailBindPoses);
  original<FnParticlesSetTrailBindPoses>(kParticlesSetTrailBindPoses)(self, p, poses);
  const bool record = rs::registry_on();
  if (streaming() || record) {
    rs::Mirror::ParticlesArgs a;
    const int64_t n = poses != nullptr ? poses->size() : 0;
    for (int64_t i = 0; i < n; ++i) {
      const std::array<float, 12> t = xform3_floats(poses->ptr()[i]);
      a.f.insert(a.f.end(), t.begin(), t.end());
    }
    if (record) {
      registry_particles(p.id, PtOp::SetTrailBindPoses, a);  // LAR5
    }
    if (!streaming()) {
      return;
    }
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r =
        mirror().particles_call(p.id, PtOp::SetTrailBindPoses, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesSetTrailBindPoses, p.id, r,
              rs::MultimeshArgs().floats("bind_poses", a.f.data(), a.f.size()));
#endif
  }
}

void hook_particles_request_process(void *self, RID p) {
  OffmainGuard inflight;

  bump(kParticlesRequestProcess);
  original<FnRidOnly>(kParticlesRequestProcess)(self, p);
  pt_tap(kParticlesRequestProcess, p, PtOp::RequestProcess, rs::Mirror::ParticlesArgs()
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs()));
}

void hook_particles_restart(void *self, RID p) {
  OffmainGuard inflight;

  bump(kParticlesRestart);
  original<FnRidOnly>(kParticlesRestart)(self, p);
  pt_tap(kParticlesRestart, p, PtOp::Restart, rs::Mirror::ParticlesArgs()
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs()));
}

void hook_particles_set_subemitter(void *self, RID p, RID sub) {
  OffmainGuard inflight;

  bump(kParticlesSetSubemitter);
  original<FnSetMaterial>(kParticlesSetSubemitter)(self, p, sub);
  if (rs::registry_on()) {
    rs::registry_note_particles(p.id, rs::RegistryParticlesOp::Subemitter, 0, sub.id, nullptr,
                                0);  // LAR5
  }
  if (streaming()) {
    rs::Mirror::ParticlesArgs a;
    a.rid = sub.id;
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r =
        mirror().particles_call(p.id, PtOp::SetSubemitter, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesSetSubemitter, p.id, r,
              rs::MultimeshArgs()
                  .id("subemitter_particles", r.ref_id)
                  .rid("subemitter_particles_rid", sub.id));
#endif
  }
}

void hook_particles_emit(void *self, RID p, const Transform3D *transform, const Vector3 *velocity,
                         const Color *color, const Color *custom, uint32_t flags) {
  OffmainGuard inflight;

  bump(kParticlesEmit);
  original<FnParticlesEmit>(kParticlesEmit)(self, p, transform, velocity, color, custom, flags);
  if (streaming() && transform != nullptr && velocity != nullptr && color != nullptr &&
      custom != nullptr) {
    rs::Mirror::ParticlesArgs a;
    const std::array<float, 12> t = xform3_floats(*transform);
    a.f.assign(t.begin(), t.end());
    for (float v : {velocity->x, velocity->y, velocity->z, color->r, color->g, color->b, color->a,
                    custom->r, custom->g, custom->b, custom->a}) {
      a.f.push_back(v);
    }
    a.flags = flags;
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r =
        mirror().particles_call(p.id, PtOp::Emit, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesEmit, p.id, r,
              rs::MultimeshArgs()
                  .floats("transform", a.f.data(), 12)
                  .floats("velocity", a.f.data() + 12, 3)
                  .floats("color", a.f.data() + 15, 4)
                  .floats("custom", a.f.data() + 19, 4)
                  .i64("emit_flags", flags)
                  .i64("restarts", static_cast<int64_t>(r.restarts)));
#endif
  }
}

void hook_particles_set_draw_order(void *self, RID p, int32_t order_value) {
  OffmainGuard inflight;

  bump(kParticlesSetDrawOrder);
  original<FnRidEnum>(kParticlesSetDrawOrder)(self, p, order_value);
  pt_tap(kParticlesSetDrawOrder, p, PtOp::SetDrawOrder, pt_int(order_value)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("order", order_value)));
}

void hook_particles_set_draw_passes(void *self, RID p, int count) {
  OffmainGuard inflight;

  bump(kParticlesSetDrawPasses);
  original<FnRidInt>(kParticlesSetDrawPasses)(self, p, count);
  pt_tap(kParticlesSetDrawPasses, p, PtOp::SetDrawPasses, pt_int(count)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("count", count)));
}

void hook_particles_set_draw_pass_mesh(void *self, RID p, int pass, RID mesh) {
  OffmainGuard inflight;

  bump(kParticlesSetDrawPassMesh);
  rs::materialize(mesh.id, rs::RefKind::Mesh);  // G8r: a pre-arm mesh is adopted at first reference
  original<FnParticlesSetDrawPassMesh>(kParticlesSetDrawPassMesh)(self, p, pass, mesh);
  if (rs::registry_on()) {
    rs::registry_note_particles(p.id, rs::RegistryParticlesOp::DrawPassMesh, pass, mesh.id,
                                nullptr, 0);  // LAR5
  }
  if (streaming()) {
    rs::Mirror::ParticlesArgs a;
    a.i = pass;
    a.rid = mesh.id;
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r =
        mirror().particles_call(p.id, PtOp::SetDrawPassMesh, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesSetDrawPassMesh, p.id, r,
              rs::MultimeshArgs().i64("pass", pass).id("mesh", r.ref_id).rid("mesh_rid", mesh.id));
#endif
  }
}

void hook_particles_set_emission_transform(void *self, RID p, const Transform3D *transform) {
  OffmainGuard inflight;

  bump(kParticlesSetEmissionTransform);
  original<FnParticlesSetTransform3d>(kParticlesSetEmissionTransform)(self, p, transform);
  if (transform != nullptr) {
    const std::array<float, 12> t = xform3_floats(*transform);
    pt_tap(kParticlesSetEmissionTransform, p, PtOp::SetEmissionTransform, pt_floats(t.data(), 12)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().floats("transform", t.data(), 12)));
  }
}

void hook_particles_set_emitter_velocity(void *self, RID p, const Vector3 *velocity) {
  OffmainGuard inflight;

  bump(kParticlesSetEmitterVelocity);
  original<FnParticlesSetVector3>(kParticlesSetEmitterVelocity)(self, p, velocity);
  if (velocity != nullptr) {
    const float v[3] = {velocity->x, velocity->y, velocity->z};
    pt_tap(kParticlesSetEmitterVelocity, p, PtOp::SetEmitterVelocity, pt_floats(v, 3)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().floats("velocity", v, 3)));
  }
}

void hook_particles_set_interp_to_end(void *self, RID p, float interp) {
  OffmainGuard inflight;

  bump(kParticlesSetInterpToEnd);
  original<FnRidFloat>(kParticlesSetInterpToEnd)(self, p, interp);
  pt_tap(kParticlesSetInterpToEnd, p, PtOp::SetInterpToEnd, pt_floats(&interp, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("interp", interp)));
}

#undef GRC_PARTICLES_LOG_ARGS

void hook_set_custom_rect(void *self, RID item, bool enabled, const Rect2 *rect) {
  OffmainGuard inflight;

  bump(kSetCustomRect);
  if (rect != nullptr) {
    ItemCustomRectKey key;
    zero(&key);
    key.item = item.id;
    key.enabled = enabled;
    key.rect = *rect;
    log_entry(&g_set_custom_rects, pod(key));
    if (streaming()) {
      mirror().set_custom_rect(item.id, enabled, to_rect(*rect), current_frame());
    }
  }
  original<FnSetCustomRect>(kSetCustomRect)(self, item, enabled, rect);
}

void hook_set_self_modulate(void *self, RID item, const Color *color) {
  OffmainGuard inflight;

  bump(kSetSelfModulate);
  if (color != nullptr) {
    ItemColorKey key;
    zero(&key);
    key.item = item.id;
    key.color = *color;
    log_entry(&g_set_self_modulates, pod(key));
    if (streaming()) {
      mirror().set_self_modulate(item.id, to_color(*color), current_frame());
    }
  }
  original<FnSetModulate>(kSetSelfModulate)(self, item, color);
}

void hook_set_visibility_layer(void *self, RID item, uint32_t layer) {
  OffmainGuard inflight;

  bump(kSetVisibilityLayer);
  log_entry(&g_set_visibility_layers, item_value(item, static_cast<int64_t>(layer)));
  if (streaming()) {
    mirror().set_visibility_layer(item.id, layer, current_frame());
  }
  original<FnRidU32>(kSetVisibilityLayer)(self, item, layer);
}

void hook_set_z_index(void *self, RID item, int z) {
  OffmainGuard inflight;

  bump(kSetZIndex);
  log_entry(&g_set_z_indices, item_value(item, z));
  if (streaming()) {
    mirror().set_z_index(item.id, z, current_frame());
  }
  original<FnRidInt>(kSetZIndex)(self, item, z);
}

void hook_set_draw_index(void *self, RID item, int index) {
  OffmainGuard inflight;

  bump(kSetDrawIndex);
  log_entry(&g_set_draw_indices, item_value(item, index));
  if (streaming()) {
    mirror().set_draw_index(item.id, index, current_frame());
  }
  original<FnRidInt>(kSetDrawIndex)(self, item, index);
}

void hook_set_z_as_relative(void *self, RID item, bool relative) {
  OffmainGuard inflight;

  bump(kSetZAsRelative);
  log_entry(&g_set_z_as_relatives, item_value(item, relative ? 1 : 0));
  if (streaming()) {
    mirror().set_z_relative(item.id, relative, current_frame());
  }
  original<FnRidBool>(kSetZAsRelative)(self, item, relative);
}

void hook_set_draw_behind_parent(void *self, RID item, bool behind) {
  OffmainGuard inflight;

  bump(kSetDrawBehindParent);
  log_entry(&g_set_draw_behinds, item_value(item, behind ? 1 : 0));
  if (streaming()) {
    mirror().set_behind(item.id, behind, current_frame());
  }
  original<FnRidBool>(kSetDrawBehindParent)(self, item, behind);
}

// --- calibrator 5 hooks -----------------------------------
//
// Counted, captured into counters.json and written to the texture hook log
// (G2a); since G2b2 (render-stream/2) the texture, filter and repeat hooks are
// mirror taps too, and canvas_item_add_lcd_texture_rect_region is an
// unsupported command (/2 declares it in observed_unsupported_ops). Since G2d
// the four canvas_texture_* hooks are mirror taps too.

RID hook_texture_2d_placeholder_create(void *self) {
  OffmainGuard inflight;

  bump(kTexture2dPlaceholderCreate);
  const RID result = original<FnCreate>(kTexture2dPlaceholderCreate)(self);
  registry_create(result.id, rs::RegistryKind::TexturePlaceholder);
  log_entry(&g_placeholder_creates, rids(result.id));
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("texture_2d_placeholder_create");
  if (streaming() && !omit) {
    mirror().texture_2d_placeholder_create(result.id, current_frame());
  }
  resources().texture_2d_placeholder_create(tap_context(), result.id, omit);
  return result;
}

void hook_texture_replace(void *self, RID texture, RID by_texture) {
  OffmainGuard inflight;

  bump(kTextureReplace);
  // G8r: either side may be a pre-arm texture; adopt it before the dummy frees the by-texture.
  rs::materialize(texture.id, rs::RefKind::Texture);
  rs::materialize_texture_replace_source(by_texture.id);
  log_entry(&g_texture_replaces, rids(texture.id, by_texture.id));
  if (rs::registry_on()) {
    // LAR0 (design R5): the engine frees by_texture inside the call, with no free of its own.
    // Before the forward, the source image is the content the target takes.
    if (rs::hold_active()) hold_note_replace(self, texture.id, by_texture.id);
    else rs::registry_note_replace(texture.id, by_texture.id);
  }
  original<FnSetMaterial>(kTextureReplace)(self, texture, by_texture);
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("texture_replace");
  if (streaming() && !omit) {
    // A refused target takes the replacement content and publishes its material parameters.
    rs::RecoverInfo recovered;
    if (rs::adopt_texture_refused(texture.id) &&
        mirror().texture_replace_recover(texture.id, by_texture.id, current_frame(), &recovered)) {
      rs::adopt_texture_recovered(texture.id, rs::RecoverPath::Replace, current_frame(), recovered);
    } else {
      mirror().texture_replace(texture.id, by_texture.id, current_frame());
    }
  }
  resources().texture_replace(tap_context(), texture.id, by_texture.id, omit);
}

void hook_viewport_set_default_texture_filter(void *self, RID viewport, int32_t filter) {
  OffmainGuard inflight;

  bump(kViewportSetDefaultTextureFilter);
  log_entry(&g_viewport_texture_filters, item_value(viewport, filter));
  if (streaming()) {
    mirror().viewport_set_texture_filter(viewport.id, filter, current_frame());
  }
  original<FnRidEnum>(kViewportSetDefaultTextureFilter)(self, viewport, filter);
  resources().viewport_set_default_texture_filter(tap_context(), viewport.id, filter);
}

void hook_viewport_set_default_texture_repeat(void *self, RID viewport, int32_t repeat) {
  OffmainGuard inflight;

  bump(kViewportSetDefaultTextureRepeat);
  log_entry(&g_viewport_texture_repeats, item_value(viewport, repeat));
  if (streaming()) {
    mirror().viewport_set_texture_repeat(viewport.id, repeat, current_frame());
  }
  original<FnRidEnum>(kViewportSetDefaultTextureRepeat)(self, viewport, repeat);
  resources().viewport_set_default_texture_repeat(tap_context(), viewport.id, repeat);
}

RID hook_canvas_texture_create(void *self) {
  OffmainGuard inflight;

  bump(kCanvasTextureCreate);
  RID result = original<FnCreate>(kCanvasTextureCreate)(self);
  // The opt-in headless shim (GRC_HEADLESS_CANVAS_TEXTURE=synthesize, rs_canvas_texture_shim.h):
  // the dummy storage's RID() becomes a private RID before anything -- log, mirror, engine --
  // sees it. Off, or a non-null engine result: unchanged.
  result.id = rs::canvas_texture_shim().on_create(result.id, current_frame());
  // LAR1: the registry's CanvasTexture entry (kind and a fresh, all-default payload).
  registry_create(result.id, rs::RegistryKind::CanvasTexture);
  log_entry(&g_canvas_texture_creates, rids(result.id));
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("canvas_texture_create");
  if (streaming() && !omit) {
    mirror().canvas_texture_create(result.id, current_frame());
  }
  resources().canvas_texture_create(tap_context(), result.id, omit);
  return result;
}

void hook_canvas_texture_set_channel(void *self, RID canvas_texture, int32_t channel,
                                     RID texture) {
  OffmainGuard inflight;

  bump(kCanvasTextureSetChannel);
  rs::materialize(texture.id, rs::RefKind::Texture);
  ChannelKey key;
  zero(&key);
  key.canvas_texture = canvas_texture.id;
  key.channel = channel;
  key.texture = texture.id;
  log_entry(&g_canvas_texture_channels, pod(key));
  if (rs::registry_on()) {
    rs::registry_note_canvas_channel(canvas_texture.id, channel, texture.id);  // LAR1
  }
  original<FnCanvasTextureSetChannel>(kCanvasTextureSetChannel)(self, canvas_texture, channel,
                                                                texture);
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("canvas_texture_set_channel");
  if (streaming() && !omit) {
    mirror().canvas_texture_set_channel(canvas_texture.id, channel, texture.id, current_frame());
  }
  resources().canvas_texture_set_channel(tap_context(), canvas_texture.id, channel, texture.id,
                                         omit);
}

void hook_canvas_texture_set_texture_filter(void *self, RID canvas_texture, int32_t filter) {
  OffmainGuard inflight;

  bump(kCanvasTextureSetTextureFilter);
  log_entry(&g_canvas_texture_filters, item_value(canvas_texture, filter));
  if (rs::registry_on()) {
    rs::registry_note_canvas_filter(canvas_texture.id, filter);  // LAR1
  }
  original<FnRidEnum>(kCanvasTextureSetTextureFilter)(self, canvas_texture, filter);
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("canvas_texture_set_texture_filter");
  if (streaming() && !omit) {
    mirror().canvas_texture_set_filter(canvas_texture.id, filter, current_frame());
  }
  resources().canvas_texture_set_filter(tap_context(), canvas_texture.id, filter, omit);
}

void hook_canvas_texture_set_texture_repeat(void *self, RID canvas_texture, int32_t repeat) {
  OffmainGuard inflight;

  bump(kCanvasTextureSetTextureRepeat);
  log_entry(&g_canvas_texture_repeats, item_value(canvas_texture, repeat));
  if (rs::registry_on()) {
    rs::registry_note_canvas_repeat(canvas_texture.id, repeat);  // LAR1
  }
  original<FnRidEnum>(kCanvasTextureSetTextureRepeat)(self, canvas_texture, repeat);
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("canvas_texture_set_texture_repeat");
  if (streaming() && !omit) {
    mirror().canvas_texture_set_repeat(canvas_texture.id, repeat, current_frame());
  }
  resources().canvas_texture_set_repeat(tap_context(), canvas_texture.id, repeat, omit);
}

void hook_set_default_texture_filter(void *self, RID item, int32_t filter) {
  OffmainGuard inflight;

  bump(kSetDefaultTextureFilter);
  log_entry(&g_item_texture_filters, item_value(item, filter));
  if (streaming()) {
    mirror().set_texture_filter(item.id, filter, current_frame());
  }
  original<FnRidEnum>(kSetDefaultTextureFilter)(self, item, filter);
  resources().canvas_item_set_default_texture_filter(tap_context(), item.id, filter);
}

void hook_set_default_texture_repeat(void *self, RID item, int32_t repeat) {
  OffmainGuard inflight;

  bump(kSetDefaultTextureRepeat);
  log_entry(&g_item_texture_repeats, item_value(item, repeat));
  if (streaming()) {
    mirror().set_texture_repeat(item.id, repeat, current_frame());
  }
  original<FnRidEnum>(kSetDefaultTextureRepeat)(self, item, repeat);
  resources().canvas_item_set_default_texture_repeat(tap_context(), item.id, repeat);
}

void hook_add_lcd_texture_rect_region(void *self, RID item, const Rect2 *rect, RID texture,
                                      const Rect2 *source, const Color *modulate) {
  OffmainGuard inflight;

  bump(kAddLcdTextureRectRegion);
  tap_unsupported(item, "canvas_item_add_lcd_texture_rect_region");
  if (rect != nullptr && source != nullptr && modulate != nullptr) {
    LcdRectKey key;
    zero(&key);
    key.item = item.id;
    key.rect = *rect;
    key.texture = texture.id;
    key.source = *source;
    key.modulate = *modulate;
    log_entry(&g_lcd_rects, pod(key));
  }
  original<FnAddLcdTextureRectRegion>(kAddLcdTextureRectRegion)(self, item, rect, texture, source,
                                                                modulate);
}

// --- calibrator 6 hook ------------------------------
//
// canvas_item_add_clip_ignore was an unsupported command (reason unsupported-op) until G5d; it is
// now the /4 add_clip_ignore command, replayed in order. The hook still logs
// it (item, ignore) into counters.json's captured, deduplicated like every other optional setter,
// so a calibration run can tell the two toggle directions apart.

void hook_add_clip_ignore(void *self, RID item, bool ignore) {
  OffmainGuard inflight;

  bump(kAddClipIgnore);
  log_entry(&g_clip_ignores, item_value(item, ignore ? 1 : 0));
  if (streaming()) {
    mirror().add_clip_ignore(item.id, ignore, current_frame());
  }
  original<FnRidBool>(kAddClipIgnore)(self, item, ignore);
}

// --- hook table --------------------------------------------------------------

struct HookSpec {
  HookId id;
  const char *name;  // record slot key == RenderingServer method name
  void *hook;
};

template <typename F>
void *as_ptr(F *function) {
  return reinterpret_cast<void *>(function);
}

void hook_canvas_texture_set_shading_parameters(void *self, RID rid, const Color *color,
                                                  float shininess) {
  bump(kCanvasTextureSetShadingParameters);
  original<FnCanvasTextureShading>(kCanvasTextureSetShadingParameters)(self, rid, color, shininess);
  if (rs::registry_on() && color)
    rs::registry_note_canvas_shading(rid.id, {color->r, color->g, color->b, color->a}, shininess);
}

void hook_material_set_next_pass(void *self, RID rid, RID next) {
  bump(kMaterialSetNextPass);
  original<FnSetMaterial>(kMaterialSetNextPass)(self, rid, next);
  if (rs::registry_on()) rs::registry_note_material_next_pass(rid.id, next.id);
}

void hook_material_set_render_priority(void *self, RID rid, int priority) {
  bump(kMaterialSetRenderPriority);
  original<FnRidInt>(kMaterialSetRenderPriority)(self, rid, priority);
  if (rs::registry_on()) rs::registry_note_material_priority(rid.id, priority);
}

// Registry-only thunks. They never enter attachment-owned logs, mirrors, workers or adoption.
// These RIDs have no complete descriptor getter. Buffers, images, meshes and shader code are
// deliberately absent: a rendered host can read those back when it arms.

RID lean_canvas_texture_create(void *self) {
  bump(kCanvasTextureCreate);
  const RID result = original<FnCreate>(kCanvasTextureCreate)(self);
  registry_create(result.id, rs::RegistryKind::CanvasTexture);
  return result;
}

RID lean_multimesh_create(void *self) {
  bump(kMultimeshCreate);
  const RID result = original<FnCreate>(kMultimeshCreate)(self);
  registry_create(result.id, rs::RegistryKind::Multimesh);
  return result;
}

RID lean_particles_create(void *self) {
  bump(kParticlesCreate);
  const RID result = original<FnCreate>(kParticlesCreate)(self);
  registry_create(result.id, rs::RegistryKind::Particles);
  if (rs::registry_on()) rs::registry_note_particles_restart_on_adopt(result.id);
  return result;
}

RID lean_material_create(void *self) {
  bump(kMaterialCreate);
  const RID result = original<FnCreate>(kMaterialCreate)(self);
  registry_create(result.id, rs::RegistryKind::Material);
  if (rs::registry_on()) rs::registry_note_material_readback(result.id);
  return result;
}

RID lean_material_create_from_shader(void *self, RID next, int32_t priority, RID shader) {
  bump(kMaterialCreateFromShader);
  const RID result = original<FnMaterialCreateFromShader>(kMaterialCreateFromShader)(self, next, priority, shader);
  registry_create(result.id, rs::RegistryKind::Material);
  if (rs::registry_on()) {
    rs::registry_note_material_shader(result.id, shader.id);
    rs::registry_note_material_next_pass(result.id, next.id);
    rs::registry_note_material_priority(result.id, priority);
    rs::registry_note_material_readback(result.id);
  }
  return result;
}

void lean_material_set_shader(void *self, RID material, RID shader) {
  bump(kMaterialSetShader);
  original<FnSetMaterial>(kMaterialSetShader)(self, material, shader);
  if (rs::registry_on()) rs::registry_note_material_shader(material.id, shader.id);
}

// Sampler arrays expose no length through RS getters. Keep only the load-time bindings;
// shader code and material values still come from the rendered server at attach.
void lean_shader_set_default_texture_parameter(void *self, RID shader, const void *name,
                                                RID texture, int32_t index) {
  bump(kShaderSetDefaultTextureParameter);
  original<FnShaderSetDefaultTextureParameter>(kShaderSetDefaultTextureParameter)(
      self, shader, name, texture, index);
  if (!rs::registry_on()) return;
  if (!rs::registry_lookup(shader.id, nullptr))
    registry_create(shader.id, rs::RegistryKind::Shader);
  rs::registry_note_shader_default_texture(shader.id, rs::decode_string_name(name), texture.id, index);
}

void lean_free(void *self, RID rid) {
  bump(kFree);
  if (rs::registry_on()) rs::registry_note_free(rid.id);
  original<FnFree>(kFree)(self, rid);
}

void lean_canvas_texture_set_channel(void *self, RID canvas_texture, int32_t channel,
                                     RID texture) {
  bump(kCanvasTextureSetChannel);
  original<FnCanvasTextureSetChannel>(kCanvasTextureSetChannel)(self, canvas_texture, channel,
                                                                texture);
  if (rs::registry_on()) rs::registry_note_canvas_channel(canvas_texture.id, channel, texture.id);
}

void lean_canvas_texture_set_texture_filter(void *self, RID canvas_texture, int32_t filter) {
  bump(kCanvasTextureSetTextureFilter);
  original<FnRidEnum>(kCanvasTextureSetTextureFilter)(self, canvas_texture, filter);
  if (rs::registry_on()) rs::registry_note_canvas_filter(canvas_texture.id, filter);
}

void lean_canvas_texture_set_texture_repeat(void *self, RID canvas_texture, int32_t repeat) {
  bump(kCanvasTextureSetTextureRepeat);
  original<FnRidEnum>(kCanvasTextureSetTextureRepeat)(self, canvas_texture, repeat);
  if (rs::registry_on()) rs::registry_note_canvas_repeat(canvas_texture.id, repeat);
}

void lean_multimesh_allocate_data(void *self, RID multimesh, int instances, int32_t format,
                                  bool colors, bool custom, bool indirect) {
  bump(kMultimeshAllocateData);
  original<FnMultimeshAllocateData>(kMultimeshAllocateData)(self, multimesh, instances, format,
                                                            colors, custom, indirect);
  if (rs::registry_on()) rs::registry_note_multimesh_allocate(multimesh.id, instances, format, colors, custom, indirect);
}

void lean_multimesh_set_mesh(void *self, RID multimesh, RID mesh) {
  bump(kMultimeshSetMesh);
  original<FnSetMaterial>(kMultimeshSetMesh)(self, multimesh, mesh);
  if (rs::registry_on()) rs::registry_note_multimesh_mesh(multimesh.id, mesh.id);
}

void lean_particles_set_mode(void *self, RID p, int32_t mode) {
  bump(kParticlesSetMode);
  original<FnRidEnum>(kParticlesSetMode)(self, p, mode);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Mode, mode, 0, nullptr, 0);
}

void lean_particles_set_emitting(void *self, RID p, bool enable) {
  bump(kParticlesSetEmitting);
  original<FnRidBool>(kParticlesSetEmitting)(self, p, enable);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Emitting, enable, 0, nullptr, 0);
}

void lean_particles_set_amount(void *self, RID p, int amount) {
  bump(kParticlesSetAmount);
  original<FnRidInt>(kParticlesSetAmount)(self, p, amount);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Amount, amount, 0, nullptr, 0);
}

void lean_particles_set_amount_ratio(void *self, RID p, float ratio) {
  bump(kParticlesSetAmountRatio);
  original<FnRidFloat>(kParticlesSetAmountRatio)(self, p, ratio);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(ratio);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetAmountRatio, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_lifetime(void *self, RID p, double lifetime) {
  bump(kParticlesSetLifetime);
  original<FnRidDouble>(kParticlesSetLifetime)(self, p, lifetime);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(lifetime);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetLifetime, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_one_shot(void *self, RID p, bool one_shot) {
  bump(kParticlesSetOneShot);
  original<FnRidBool>(kParticlesSetOneShot)(self, p, one_shot);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::OneShot, one_shot, 0, nullptr, 0);
}

void lean_particles_set_pre_process_time(void *self, RID p, double time) {
  bump(kParticlesSetPreProcessTime);
  original<FnRidDouble>(kParticlesSetPreProcessTime)(self, p, time);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(time);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetPreProcessTime, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_explosiveness_ratio(void *self, RID p, float ratio) {
  bump(kParticlesSetExplosivenessRatio);
  original<FnRidFloat>(kParticlesSetExplosivenessRatio)(self, p, ratio);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(ratio);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetExplosivenessRatio, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_randomness_ratio(void *self, RID p, float ratio) {
  bump(kParticlesSetRandomnessRatio);
  original<FnRidFloat>(kParticlesSetRandomnessRatio)(self, p, ratio);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(ratio);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetRandomnessRatio, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_custom_aabb(void *self, RID p, const AABB *aabb) {
  bump(kParticlesSetCustomAabb);
  original<FnMeshSetCustomAabb>(kParticlesSetCustomAabb)(self, p, aabb);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  if (aabb == nullptr) return;
  const float floats[] = {aabb->position.x, aabb->position.y, aabb->position.z,
                          aabb->size.x, aabb->size.y, aabb->size.z};
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetCustomAabb, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, floats, 6);
}

void lean_particles_set_speed_scale(void *self, RID p, double scale) {
  bump(kParticlesSetSpeedScale);
  original<FnRidDouble>(kParticlesSetSpeedScale)(self, p, scale);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(scale);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetSpeedScale, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_use_local_coordinates(void *self, RID p, bool enable) {
  bump(kParticlesSetUseLocalCoordinates);
  original<FnRidBool>(kParticlesSetUseLocalCoordinates)(self, p, enable);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Local, enable, 0, nullptr, 0);
}

void lean_particles_set_process_material(void *self, RID p, RID material) {
  bump(kParticlesSetProcessMaterial);
  original<FnSetMaterial>(kParticlesSetProcessMaterial)(self, p, material);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::ProcessMaterial, 0, material.id, nullptr, 0);
}

void lean_particles_set_fixed_fps(void *self, RID p, int fps) {
  bump(kParticlesSetFixedFps);
  original<FnRidInt>(kParticlesSetFixedFps)(self, p, fps);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::FixedFps, fps, 0, nullptr, 0);
}

void lean_particles_set_interpolate(void *self, RID p, bool enable) {
  bump(kParticlesSetInterpolate);
  original<FnRidBool>(kParticlesSetInterpolate)(self, p, enable);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Interpolate, enable, 0, nullptr, 0);
}

void lean_particles_set_fractional_delta(void *self, RID p, bool enable) {
  bump(kParticlesSetFractionalDelta);
  original<FnRidBool>(kParticlesSetFractionalDelta)(self, p, enable);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::FractionalDelta, enable, 0, nullptr, 0);
}

void lean_particles_set_collision_base_size(void *self, RID p, float size) {
  bump(kParticlesSetCollisionBaseSize);
  original<FnRidFloat>(kParticlesSetCollisionBaseSize)(self, p, size);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(size);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetCollisionBaseSize, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

void lean_particles_set_seed(void *self, RID p, uint32_t seed) {
  bump(kParticlesSetSeed);
  original<FnRidU32>(kParticlesSetSeed)(self, p, seed);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Seed, seed, 0, nullptr, 0);
}

void lean_particles_set_transform_align(void *self, RID p, int32_t align) {
  bump(kParticlesSetTransformAlign);
  original<FnRidEnum>(kParticlesSetTransformAlign)(self, p, align);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::TransformAlign, align, 0, nullptr, 0);
}

void lean_particles_set_trails(void *self, RID p, bool enable, float length) {
  bump(kParticlesSetTrails);
  original<FnParticlesSetTrails>(kParticlesSetTrails)(self, p, enable, length);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Trails, enable, 0, &length, 1);
}

void lean_particles_set_trail_bind_poses(void *self, RID p, const Vector<Transform3D> *poses) {
  bump(kParticlesSetTrailBindPoses);
  original<FnParticlesSetTrailBindPoses>(kParticlesSetTrailBindPoses)(self, p, poses);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  std::vector<float> floats;
  for (int64_t i = 0, n = poses != nullptr ? poses->size() : 0; i < n; ++i) {
    const auto t = xform3_floats(poses->ptr()[i]);
    floats.insert(floats.end(), t.begin(), t.end());
  }
  rs::registry_note_particles(p.id, R::TrailBindPoses, 0, 0, floats.data(), floats.size());
}

void lean_particles_set_subemitter(void *self, RID p, RID sub) {
  bump(kParticlesSetSubemitter);
  original<FnSetMaterial>(kParticlesSetSubemitter)(self, p, sub);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::Subemitter, 0, sub.id, nullptr, 0);
}

void lean_particles_set_draw_order(void *self, RID p, int32_t order_value) {
  bump(kParticlesSetDrawOrder);
  original<FnRidEnum>(kParticlesSetDrawOrder)(self, p, order_value);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::DrawOrder, order_value, 0, nullptr, 0);
}

void lean_particles_set_draw_passes(void *self, RID p, int count) {
  bump(kParticlesSetDrawPasses);
  original<FnRidInt>(kParticlesSetDrawPasses)(self, p, count);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::DrawPasses, count, 0, nullptr, 0);
}

void lean_particles_set_draw_pass_mesh(void *self, RID p, int pass, RID mesh) {
  bump(kParticlesSetDrawPassMesh);
  original<FnParticlesSetDrawPassMesh>(kParticlesSetDrawPassMesh)(self, p, pass, mesh);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  rs::registry_note_particles(p.id, R::DrawPassMesh, pass, mesh.id, nullptr, 0);
}

void lean_particles_set_emission_transform(void *self, RID p, const Transform3D *transform) {
  bump(kParticlesSetEmissionTransform);
  original<FnParticlesSetTransform3d>(kParticlesSetEmissionTransform)(self, p, transform);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  if (transform == nullptr) return;
  const auto floats = xform3_floats(*transform);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetEmissionTransform, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, floats.data(), 12);
}

void lean_particles_set_emitter_velocity(void *self, RID p, const Vector3 *velocity) {
  bump(kParticlesSetEmitterVelocity);
  original<FnParticlesSetVector3>(kParticlesSetEmitterVelocity)(self, p, velocity);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  if (velocity == nullptr) return;
  const float floats[] = {velocity->x, velocity->y, velocity->z};
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetEmitterVelocity, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, floats, 3);
}

void lean_particles_set_interp_to_end(void *self, RID p, float interp) {
  bump(kParticlesSetInterpToEnd);
  original<FnRidFloat>(kParticlesSetInterpToEnd)(self, p, interp);
  if (!rs::registry_on()) return;
  using R = rs::RegistryParticlesOp;
  const float value = static_cast<float>(interp);
  std::size_t at = 0, count = 0;
  if (rs::Mirror::particles_float_slots(PtOp::SetInterpToEnd, &at, &count))
    rs::registry_note_particles(p.id, R::Floats, at, 0, &value, 1);
}

// A proxy's base binding has no renderer getter. Retain its identity and latest target while
// detached, including frame-rate updates from AnimatedTexture, without touching stream state.
RID lean_texture_proxy_create(void *self, RID base) {
  bump(kTextureProxyCreate);
  const uint64_t adjacent = take_adjacent_viewport(base.id);
  const RID result = original<FnRidToRid>(kTextureProxyCreate)(self, base);
  if (rs::registry_on() && rs::registry_viewports())
    rs::registry_note_proxy_create(result.id, base.id, adjacent);
  return result;
}

void lean_texture_proxy_update(void *self, RID proxy, RID base) {
  bump(kTextureProxyUpdate);
  const uint64_t adjacent = take_adjacent_viewport(base.id);
  original<FnSetMaterial>(kTextureProxyUpdate)(self, proxy, base);
  if (rs::registry_on() && rs::registry_viewports())
    rs::registry_note_proxy_update(proxy.id, base.id, adjacent);
}

// These lean thunks record only descriptors; no adoption, readback, mirror or payload work.
void lean_texture_set_size_override(void *self, RID texture, int width, int height) {
  bump(kTextureSetSizeOverride);
  if (rs::registry_on()) rs::registry_note_texture_size_override(texture.id, width, height);
  original<FnTextureSetSizeOverride>(kTextureSetSizeOverride)(self, texture, width, height);
}

void lean_texture_replace(void *self, RID texture, RID by_texture) {
  bump(kTextureReplace);
  if (rs::registry_on()) rs::registry_note_replace(texture.id, by_texture.id);
  original<FnSetMaterial>(kTextureReplace)(self, texture, by_texture);
}

template <HookId Id, auto Hook> struct LeanThunk;
template <HookId Id, typename R, typename... Args, R (*Hook)(Args...)>
struct LeanThunk<Id, Hook> {
  static R call(Args... args) {
    HookAdmission::Reader reader(g_lean_admission);
    if (!reader || internal_work())
      return original<R (*)(Args...)>(Id)(std::forward<Args>(args)...);
    g_hook_entries.fetch_add(1, std::memory_order_relaxed);
    return Hook(std::forward<Args>(args)...);
  }
};

void *lean_hook(HookId id) {
  switch (id) {
  case kTextureSetSizeOverride: return as_ptr(&LeanThunk<kTextureSetSizeOverride, &lean_texture_set_size_override>::call);
  case kTextureReplace: return as_ptr(&LeanThunk<kTextureReplace, &lean_texture_replace>::call);
  case kTextureProxyCreate: return as_ptr(&LeanThunk<kTextureProxyCreate, &lean_texture_proxy_create>::call);
  case kTextureProxyUpdate: return as_ptr(&LeanThunk<kTextureProxyUpdate, &lean_texture_proxy_update>::call);
  case kCanvasTextureCreate: return as_ptr(&LeanThunk<kCanvasTextureCreate, &lean_canvas_texture_create>::call);
  case kMultimeshCreate: return as_ptr(&LeanThunk<kMultimeshCreate, &lean_multimesh_create>::call);
  case kParticlesCreate: return as_ptr(&LeanThunk<kParticlesCreate, &lean_particles_create>::call);
  case kMaterialCreate: return as_ptr(&LeanThunk<kMaterialCreate, &lean_material_create>::call);
  case kMaterialCreateFromShader: return as_ptr(&LeanThunk<kMaterialCreateFromShader, &lean_material_create_from_shader>::call);
  case kMaterialSetShader: return as_ptr(&LeanThunk<kMaterialSetShader, &lean_material_set_shader>::call);
  case kMaterialSetNextPass: return as_ptr(&LeanThunk<kMaterialSetNextPass, &hook_material_set_next_pass>::call);
  case kMaterialSetRenderPriority: return as_ptr(&LeanThunk<kMaterialSetRenderPriority, &hook_material_set_render_priority>::call);
  case kCanvasTextureSetShadingParameters: return as_ptr(&LeanThunk<kCanvasTextureSetShadingParameters, &hook_canvas_texture_set_shading_parameters>::call);
  case kShaderSetDefaultTextureParameter: return as_ptr(&LeanThunk<kShaderSetDefaultTextureParameter, &lean_shader_set_default_texture_parameter>::call);
  case kFree: return as_ptr(&LeanThunk<kFree, &lean_free>::call);
  case kCanvasTextureSetChannel: return as_ptr(&LeanThunk<kCanvasTextureSetChannel, &lean_canvas_texture_set_channel>::call);
  case kCanvasTextureSetTextureFilter: return as_ptr(&LeanThunk<kCanvasTextureSetTextureFilter, &lean_canvas_texture_set_texture_filter>::call);
  case kCanvasTextureSetTextureRepeat: return as_ptr(&LeanThunk<kCanvasTextureSetTextureRepeat, &lean_canvas_texture_set_texture_repeat>::call);
  case kMultimeshAllocateData: return as_ptr(&LeanThunk<kMultimeshAllocateData, &lean_multimesh_allocate_data>::call);
  case kMultimeshSetMesh: return as_ptr(&LeanThunk<kMultimeshSetMesh, &lean_multimesh_set_mesh>::call);
  case kParticlesSetMode: return as_ptr(&LeanThunk<kParticlesSetMode, &lean_particles_set_mode>::call);
  case kParticlesSetEmitting: return as_ptr(&LeanThunk<kParticlesSetEmitting, &lean_particles_set_emitting>::call);
  case kParticlesSetAmount: return as_ptr(&LeanThunk<kParticlesSetAmount, &lean_particles_set_amount>::call);
  case kParticlesSetAmountRatio: return as_ptr(&LeanThunk<kParticlesSetAmountRatio, &lean_particles_set_amount_ratio>::call);
  case kParticlesSetLifetime: return as_ptr(&LeanThunk<kParticlesSetLifetime, &lean_particles_set_lifetime>::call);
  case kParticlesSetOneShot: return as_ptr(&LeanThunk<kParticlesSetOneShot, &lean_particles_set_one_shot>::call);
  case kParticlesSetPreProcessTime: return as_ptr(&LeanThunk<kParticlesSetPreProcessTime, &lean_particles_set_pre_process_time>::call);
  case kParticlesSetExplosivenessRatio: return as_ptr(&LeanThunk<kParticlesSetExplosivenessRatio, &lean_particles_set_explosiveness_ratio>::call);
  case kParticlesSetRandomnessRatio: return as_ptr(&LeanThunk<kParticlesSetRandomnessRatio, &lean_particles_set_randomness_ratio>::call);
  case kParticlesSetCustomAabb: return as_ptr(&LeanThunk<kParticlesSetCustomAabb, &lean_particles_set_custom_aabb>::call);
  case kParticlesSetSpeedScale: return as_ptr(&LeanThunk<kParticlesSetSpeedScale, &lean_particles_set_speed_scale>::call);
  case kParticlesSetUseLocalCoordinates: return as_ptr(&LeanThunk<kParticlesSetUseLocalCoordinates, &lean_particles_set_use_local_coordinates>::call);
  case kParticlesSetProcessMaterial: return as_ptr(&LeanThunk<kParticlesSetProcessMaterial, &lean_particles_set_process_material>::call);
  case kParticlesSetFixedFps: return as_ptr(&LeanThunk<kParticlesSetFixedFps, &lean_particles_set_fixed_fps>::call);
  case kParticlesSetInterpolate: return as_ptr(&LeanThunk<kParticlesSetInterpolate, &lean_particles_set_interpolate>::call);
  case kParticlesSetFractionalDelta: return as_ptr(&LeanThunk<kParticlesSetFractionalDelta, &lean_particles_set_fractional_delta>::call);
  case kParticlesSetCollisionBaseSize: return as_ptr(&LeanThunk<kParticlesSetCollisionBaseSize, &lean_particles_set_collision_base_size>::call);
  case kParticlesSetSeed: return as_ptr(&LeanThunk<kParticlesSetSeed, &lean_particles_set_seed>::call);
  case kParticlesSetTransformAlign: return as_ptr(&LeanThunk<kParticlesSetTransformAlign, &lean_particles_set_transform_align>::call);
  case kParticlesSetTrails: return as_ptr(&LeanThunk<kParticlesSetTrails, &lean_particles_set_trails>::call);
  case kParticlesSetTrailBindPoses: return as_ptr(&LeanThunk<kParticlesSetTrailBindPoses, &lean_particles_set_trail_bind_poses>::call);
  case kParticlesSetSubemitter: return as_ptr(&LeanThunk<kParticlesSetSubemitter, &lean_particles_set_subemitter>::call);
  case kParticlesSetDrawOrder: return as_ptr(&LeanThunk<kParticlesSetDrawOrder, &lean_particles_set_draw_order>::call);
  case kParticlesSetDrawPasses: return as_ptr(&LeanThunk<kParticlesSetDrawPasses, &lean_particles_set_draw_passes>::call);
  case kParticlesSetDrawPassMesh: return as_ptr(&LeanThunk<kParticlesSetDrawPassMesh, &lean_particles_set_draw_pass_mesh>::call);
  case kParticlesSetEmissionTransform: return as_ptr(&LeanThunk<kParticlesSetEmissionTransform, &lean_particles_set_emission_transform>::call);
  case kParticlesSetEmitterVelocity: return as_ptr(&LeanThunk<kParticlesSetEmitterVelocity, &lean_particles_set_emitter_velocity>::call);
  case kParticlesSetInterpToEnd: return as_ptr(&LeanThunk<kParticlesSetInterpToEnd, &lean_particles_set_interp_to_end>::call);
  default: return nullptr;
  }
}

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

const HookSpec kSpecs[] = {
    {kAddRect, "canvas_item_add_rect", as_ptr(&AttachmentThunk<kAddRect, &hook_add_rect>::call)},
    {kAddTextureRect, "canvas_item_add_texture_rect", as_ptr(&AttachmentThunk<kAddTextureRect, &hook_add_texture_rect>::call)},
    {kAddTextureRectRegion, "canvas_item_add_texture_rect_region", as_ptr(&AttachmentThunk<kAddTextureRectRegion, &hook_add_texture_rect_region>::call)},
    {kAddMsdfTextureRectRegion, "canvas_item_add_msdf_texture_rect_region", as_ptr(&AttachmentThunk<kAddMsdfTextureRectRegion, &hook_add_msdf_texture_rect_region>::call)},
    {kAddPolygon, "canvas_item_add_polygon", as_ptr(&AttachmentThunk<kAddPolygon, &hook_add_polygon>::call)},
    {kTexture2dCreate, "texture_2d_create", as_ptr(&AttachmentThunk<kTexture2dCreate, &hook_texture_2d_create>::call)},
    {kTexture2dUpdate, "texture_2d_update", as_ptr(&AttachmentThunk<kTexture2dUpdate, &hook_texture_2d_update>::call)},
    {kFree, "free", as_ptr(&AttachmentThunk<kFree, &hook_free>::call)},
    {kAddTriangleArray, "canvas_item_add_triangle_array", as_ptr(&AttachmentThunk<kAddTriangleArray, &hook_add_triangle_array>::call)},
    {kAddMesh, "canvas_item_add_mesh", as_ptr(&AttachmentThunk<kAddMesh, &hook_add_mesh>::call)},
    {kAddMultimesh, "canvas_item_add_multimesh", as_ptr(&AttachmentThunk<kAddMultimesh, &hook_add_multimesh>::call)},
    {kAddNinePatch, "canvas_item_add_nine_patch", as_ptr(&AttachmentThunk<kAddNinePatch, &hook_add_nine_patch>::call)},
    {kAddPrimitive, "canvas_item_add_primitive", as_ptr(&AttachmentThunk<kAddPrimitive, &hook_add_primitive>::call)},
    {kAddLine, "canvas_item_add_line", as_ptr(&AttachmentThunk<kAddLine, &hook_add_line>::call)},
    {kAddPolyline, "canvas_item_add_polyline", as_ptr(&AttachmentThunk<kAddPolyline, &hook_add_polyline>::call)},
    {kAddCircle, "canvas_item_add_circle", as_ptr(&AttachmentThunk<kAddCircle, &hook_add_circle>::call)},
    {kAddSetTransform, "canvas_item_add_set_transform", as_ptr(&AttachmentThunk<kAddSetTransform, &hook_add_set_transform>::call)},
    {kSetTransform, "canvas_item_set_transform", as_ptr(&AttachmentThunk<kSetTransform, &hook_set_transform>::call)},
    {kSetModulate, "canvas_item_set_modulate", as_ptr(&AttachmentThunk<kSetModulate, &hook_set_modulate>::call)},
    {kCanvasItemCreate, "canvas_item_create", as_ptr(&AttachmentThunk<kCanvasItemCreate, &hook_canvas_item_create>::call)},
    {kCanvasItemClear, "canvas_item_clear", as_ptr(&AttachmentThunk<kCanvasItemClear, &hook_canvas_item_clear>::call)},
    {kSetMaterial, "canvas_item_set_material", as_ptr(&AttachmentThunk<kSetMaterial, &hook_set_material>::call)},
    {kMeshCreate, "mesh_create", as_ptr(&AttachmentThunk<kMeshCreate, &hook_mesh_create>::call)},
    {kMeshAddSurface, "mesh_add_surface", as_ptr(&AttachmentThunk<kMeshAddSurface, &hook_mesh_add_surface>::call)},
    {kMeshUpdateVertexRegion, "mesh_surface_update_vertex_region", as_ptr(&AttachmentThunk<kMeshUpdateVertexRegion, &hook_mesh_update_vertex_region>::call)},
    {kMeshUpdateAttributeRegion, "mesh_surface_update_attribute_region", as_ptr(&AttachmentThunk<kMeshUpdateAttributeRegion, &hook_mesh_update_attribute_region>::call)},
    {kMeshClear, "mesh_clear", as_ptr(&AttachmentThunk<kMeshClear, &hook_mesh_clear>::call)},
    {kMeshSetCustomAabb, "mesh_set_custom_aabb", as_ptr(&AttachmentThunk<kMeshSetCustomAabb, &hook_mesh_set_custom_aabb>::call)},
    {kShaderCreateFromCode, "shader_create_from_code", as_ptr(&AttachmentThunk<kShaderCreateFromCode, &hook_shader_create_from_code>::call)},
    {kShaderSetCode, "shader_set_code", as_ptr(&AttachmentThunk<kShaderSetCode, &hook_shader_set_code>::call)},
    {kMaterialSetParam, "material_set_param", as_ptr(&AttachmentThunk<kMaterialSetParam, &hook_material_set_param>::call)},
    {kViewportAttachCanvas, "viewport_attach_canvas", as_ptr(&AttachmentThunk<kViewportAttachCanvas, &hook_viewport_attach_canvas>::call)},
    {kViewportSetCanvasTransform, "viewport_set_canvas_transform", as_ptr(&AttachmentThunk<kViewportSetCanvasTransform, &hook_viewport_set_canvas_transform>::call)},
    {kCanvasCreate, "canvas_create", as_ptr(&AttachmentThunk<kCanvasCreate, &hook_canvas_create>::call)},
    {kSetParent, "canvas_item_set_parent", as_ptr(&AttachmentThunk<kSetParent, &hook_set_parent>::call)},
    {kSetVisible, "canvas_item_set_visible", as_ptr(&AttachmentThunk<kSetVisible, &hook_set_visible>::call)},
    {kSetClip, "canvas_item_set_clip", as_ptr(&AttachmentThunk<kSetClip, &hook_set_clip>::call)},
    {kSetCustomRect, "canvas_item_set_custom_rect", as_ptr(&AttachmentThunk<kSetCustomRect, &hook_set_custom_rect>::call)},
    {kSetSelfModulate, "canvas_item_set_self_modulate", as_ptr(&AttachmentThunk<kSetSelfModulate, &hook_set_self_modulate>::call)},
    {kSetVisibilityLayer, "canvas_item_set_visibility_layer", as_ptr(&AttachmentThunk<kSetVisibilityLayer, &hook_set_visibility_layer>::call)},
    {kSetZIndex, "canvas_item_set_z_index", as_ptr(&AttachmentThunk<kSetZIndex, &hook_set_z_index>::call)},
    {kSetDrawIndex, "canvas_item_set_draw_index", as_ptr(&AttachmentThunk<kSetDrawIndex, &hook_set_draw_index>::call)},
    {kSetZAsRelative, "canvas_item_set_z_as_relative_to_parent", as_ptr(&AttachmentThunk<kSetZAsRelative, &hook_set_z_as_relative>::call)},
    {kSetDrawBehindParent, "canvas_item_set_draw_behind_parent", as_ptr(&AttachmentThunk<kSetDrawBehindParent, &hook_set_draw_behind_parent>::call)},
    {kTexture2dPlaceholderCreate, "texture_2d_placeholder_create", as_ptr(&AttachmentThunk<kTexture2dPlaceholderCreate, &hook_texture_2d_placeholder_create>::call)},
    {kTextureReplace, "texture_replace", as_ptr(&AttachmentThunk<kTextureReplace, &hook_texture_replace>::call)},
    {kViewportSetDefaultTextureFilter, "viewport_set_default_canvas_item_texture_filter", as_ptr(&AttachmentThunk<kViewportSetDefaultTextureFilter, &hook_viewport_set_default_texture_filter>::call)},
    {kViewportSetDefaultTextureRepeat, "viewport_set_default_canvas_item_texture_repeat", as_ptr(&AttachmentThunk<kViewportSetDefaultTextureRepeat, &hook_viewport_set_default_texture_repeat>::call)},
    {kCanvasTextureCreate, "canvas_texture_create", as_ptr(&AttachmentThunk<kCanvasTextureCreate, &hook_canvas_texture_create>::call)},
    {kCanvasTextureSetShadingParameters, "canvas_texture_set_shading_parameters", as_ptr(&AttachmentThunk<kCanvasTextureSetShadingParameters, &hook_canvas_texture_set_shading_parameters>::call)},
    {kCanvasTextureSetChannel, "canvas_texture_set_channel", as_ptr(&AttachmentThunk<kCanvasTextureSetChannel, &hook_canvas_texture_set_channel>::call)},
    {kCanvasTextureSetTextureFilter, "canvas_texture_set_texture_filter", as_ptr(&AttachmentThunk<kCanvasTextureSetTextureFilter, &hook_canvas_texture_set_texture_filter>::call)},
    {kCanvasTextureSetTextureRepeat, "canvas_texture_set_texture_repeat", as_ptr(&AttachmentThunk<kCanvasTextureSetTextureRepeat, &hook_canvas_texture_set_texture_repeat>::call)},
    {kSetDefaultTextureFilter, "canvas_item_set_default_texture_filter", as_ptr(&AttachmentThunk<kSetDefaultTextureFilter, &hook_set_default_texture_filter>::call)},
    {kSetDefaultTextureRepeat, "canvas_item_set_default_texture_repeat", as_ptr(&AttachmentThunk<kSetDefaultTextureRepeat, &hook_set_default_texture_repeat>::call)},
    {kAddLcdTextureRectRegion, "canvas_item_add_lcd_texture_rect_region", as_ptr(&AttachmentThunk<kAddLcdTextureRectRegion, &hook_add_lcd_texture_rect_region>::call)},
    {kAddClipIgnore, "canvas_item_add_clip_ignore", as_ptr(&AttachmentThunk<kAddClipIgnore, &hook_add_clip_ignore>::call)},
    {kMeshCreateFromSurfaces, "mesh_create_from_surfaces", as_ptr(&AttachmentThunk<kMeshCreateFromSurfaces, &hook_mesh_create_from_surfaces>::call)},
    {kMeshUpdateSkinRegion, "mesh_surface_update_skin_region", as_ptr(&AttachmentThunk<kMeshUpdateSkinRegion, &hook_mesh_update_skin_region>::call)},
    {kMeshUpdateIndexRegion, "mesh_surface_update_index_region", as_ptr(&AttachmentThunk<kMeshUpdateIndexRegion, &hook_mesh_update_index_region>::call)},
    {kMeshSurfaceRemove, "mesh_surface_remove", as_ptr(&AttachmentThunk<kMeshSurfaceRemove, &hook_mesh_surface_remove>::call)},
    {kAddMultiline, "canvas_item_add_multiline", as_ptr(&AttachmentThunk<kAddMultiline, &hook_add_multiline>::call)},
    {kAddParticles, "canvas_item_add_particles", as_ptr(&AttachmentThunk<kAddParticles, &hook_add_particles>::call)},
    {kAddAnimationSlice, "canvas_item_add_animation_slice", as_ptr(&AttachmentThunk<kAddAnimationSlice, &hook_add_animation_slice>::call)},
    {kAttachSkeleton, "canvas_item_attach_skeleton", as_ptr(&AttachmentThunk<kAttachSkeleton, &hook_attach_skeleton>::call)},
    {kShaderCreate, "shader_create", as_ptr(&AttachmentThunk<kShaderCreate, &hook_shader_create>::call)},
    {kShaderSetDefaultTextureParameter, "shader_set_default_texture_parameter", as_ptr(&AttachmentThunk<kShaderSetDefaultTextureParameter, &hook_shader_set_default_texture_parameter>::call)},
    {kMaterialCreate, "material_create", as_ptr(&AttachmentThunk<kMaterialCreate, &hook_material_create>::call)},
    {kMaterialCreateFromShader, "material_create_from_shader", as_ptr(&AttachmentThunk<kMaterialCreateFromShader, &hook_material_create_from_shader>::call)},
    {kMaterialSetNextPass, "material_set_next_pass", as_ptr(&AttachmentThunk<kMaterialSetNextPass, &hook_material_set_next_pass>::call)},
    {kMaterialSetRenderPriority, "material_set_render_priority", as_ptr(&AttachmentThunk<kMaterialSetRenderPriority, &hook_material_set_render_priority>::call)},
    {kMaterialSetShader, "material_set_shader", as_ptr(&AttachmentThunk<kMaterialSetShader, &hook_material_set_shader>::call)},
    {kSetCanvasModulate, "canvas_set_modulate", as_ptr(&AttachmentThunk<kSetCanvasModulate, &hook_set_canvas_modulate>::call)},
    {kSetUseParentMaterial, "canvas_item_set_use_parent_material", as_ptr(&AttachmentThunk<kSetUseParentMaterial, &hook_set_use_parent_material>::call)},
    {kSetInstanceShaderParameter, "canvas_item_set_instance_shader_parameter", as_ptr(&AttachmentThunk<kSetInstanceShaderParameter, &hook_set_instance_shader_parameter>::call)},
    {kCanvasLightAttachToCanvas, "canvas_light_attach_to_canvas", as_ptr(&AttachmentThunk<kCanvasLightAttachToCanvas, &hook_canvas_light_attach_to_canvas>::call)},
    {kViewportRemoveCanvas, "viewport_remove_canvas", as_ptr(&AttachmentThunk<kViewportRemoveCanvas, &hook_viewport_remove_canvas>::call)},
    {kViewportSetGlobalCanvasTransform, "viewport_set_global_canvas_transform", as_ptr(&AttachmentThunk<kViewportSetGlobalCanvasTransform, &hook_viewport_set_global_canvas_transform>::call)},
    {kViewportSetCanvasStacking, "viewport_set_canvas_stacking", as_ptr(&AttachmentThunk<kViewportSetCanvasStacking, &hook_viewport_set_canvas_stacking>::call)},
    {kCanvasSetItemMirroring, "canvas_set_item_mirroring", as_ptr(&AttachmentThunk<kCanvasSetItemMirroring, &hook_canvas_set_item_mirroring>::call)},
    {kCanvasSetItemRepeat, "canvas_set_item_repeat", as_ptr(&AttachmentThunk<kCanvasSetItemRepeat, &hook_canvas_set_item_repeat>::call)},
    {kCanvasSetParent, "canvas_set_parent", as_ptr(&AttachmentThunk<kCanvasSetParent, &hook_canvas_set_parent>::call)},
    {kTextureSetPath, "texture_set_path", as_ptr(&AttachmentThunk<kTextureSetPath, &hook_texture_set_path>::call)},
    {kSetCopyToBackbuffer, "canvas_item_set_copy_to_backbuffer", as_ptr(&AttachmentThunk<kSetCopyToBackbuffer, &hook_set_copy_to_backbuffer>::call)},
    {kSetCanvasGroupMode, "canvas_item_set_canvas_group_mode", as_ptr(&AttachmentThunk<kSetCanvasGroupMode, &hook_set_canvas_group_mode>::call)},
    {kDraw, "draw", as_ptr(&AttachmentThunk<kDraw, &hook_draw>::call)},
    {kMultimeshCreate, "multimesh_create", as_ptr(&AttachmentThunk<kMultimeshCreate, &hook_multimesh_create>::call)},
    {kMultimeshAllocateData, "multimesh_allocate_data", as_ptr(&AttachmentThunk<kMultimeshAllocateData, &hook_multimesh_allocate_data>::call)},
    {kMultimeshSetMesh, "multimesh_set_mesh", as_ptr(&AttachmentThunk<kMultimeshSetMesh, &hook_multimesh_set_mesh>::call)},
    {kMultimeshInstanceSetTransform, "multimesh_instance_set_transform", as_ptr(&AttachmentThunk<kMultimeshInstanceSetTransform, &hook_multimesh_instance_set_transform>::call)},
    {kMultimeshInstanceSetTransform2d, "multimesh_instance_set_transform_2d", as_ptr(&AttachmentThunk<kMultimeshInstanceSetTransform2d, &hook_multimesh_instance_set_transform_2d>::call)},
    {kMultimeshInstanceSetColor, "multimesh_instance_set_color", as_ptr(&AttachmentThunk<kMultimeshInstanceSetColor, &hook_multimesh_instance_set_color>::call)},
    {kMultimeshInstanceSetCustomData, "multimesh_instance_set_custom_data", as_ptr(&AttachmentThunk<kMultimeshInstanceSetCustomData, &hook_multimesh_instance_set_custom_data>::call)},
    {kMultimeshSetCustomAabb, "multimesh_set_custom_aabb", as_ptr(&AttachmentThunk<kMultimeshSetCustomAabb, &hook_multimesh_set_custom_aabb>::call)},
    {kMultimeshSetBuffer, "multimesh_set_buffer", as_ptr(&AttachmentThunk<kMultimeshSetBuffer, &hook_multimesh_set_buffer>::call)},
    {kMultimeshSetBufferInterpolated, "multimesh_set_buffer_interpolated", as_ptr(&AttachmentThunk<kMultimeshSetBufferInterpolated, &hook_multimesh_set_buffer_interpolated>::call)},
    {kMultimeshSetPhysicsInterpolated, "multimesh_set_physics_interpolated", as_ptr(&AttachmentThunk<kMultimeshSetPhysicsInterpolated, &hook_multimesh_set_physics_interpolated>::call)},
    {kMultimeshSetVisibleInstances, "multimesh_set_visible_instances", as_ptr(&AttachmentThunk<kMultimeshSetVisibleInstances, &hook_multimesh_set_visible_instances>::call)},
    {kParticlesCreate, "particles_create", as_ptr(&AttachmentThunk<kParticlesCreate, &hook_particles_create>::call)},
    {kParticlesSetMode, "particles_set_mode", as_ptr(&AttachmentThunk<kParticlesSetMode, &hook_particles_set_mode>::call)},
    {kParticlesSetEmitting, "particles_set_emitting", as_ptr(&AttachmentThunk<kParticlesSetEmitting, &hook_particles_set_emitting>::call)},
    {kParticlesSetAmount, "particles_set_amount", as_ptr(&AttachmentThunk<kParticlesSetAmount, &hook_particles_set_amount>::call)},
    {kParticlesSetAmountRatio, "particles_set_amount_ratio", as_ptr(&AttachmentThunk<kParticlesSetAmountRatio, &hook_particles_set_amount_ratio>::call)},
    {kParticlesSetLifetime, "particles_set_lifetime", as_ptr(&AttachmentThunk<kParticlesSetLifetime, &hook_particles_set_lifetime>::call)},
    {kParticlesSetOneShot, "particles_set_one_shot", as_ptr(&AttachmentThunk<kParticlesSetOneShot, &hook_particles_set_one_shot>::call)},
    {kParticlesSetPreProcessTime, "particles_set_pre_process_time", as_ptr(&AttachmentThunk<kParticlesSetPreProcessTime, &hook_particles_set_pre_process_time>::call)},
    {kParticlesRequestProcessTime, "particles_request_process_time", as_ptr(&AttachmentThunk<kParticlesRequestProcessTime, &hook_particles_request_process_time>::call)},
    {kParticlesSetExplosivenessRatio, "particles_set_explosiveness_ratio", as_ptr(&AttachmentThunk<kParticlesSetExplosivenessRatio, &hook_particles_set_explosiveness_ratio>::call)},
    {kParticlesSetRandomnessRatio, "particles_set_randomness_ratio", as_ptr(&AttachmentThunk<kParticlesSetRandomnessRatio, &hook_particles_set_randomness_ratio>::call)},
    {kParticlesSetCustomAabb, "particles_set_custom_aabb", as_ptr(&AttachmentThunk<kParticlesSetCustomAabb, &hook_particles_set_custom_aabb>::call)},
    {kParticlesSetSpeedScale, "particles_set_speed_scale", as_ptr(&AttachmentThunk<kParticlesSetSpeedScale, &hook_particles_set_speed_scale>::call)},
    {kParticlesSetUseLocalCoordinates, "particles_set_use_local_coordinates", as_ptr(&AttachmentThunk<kParticlesSetUseLocalCoordinates, &hook_particles_set_use_local_coordinates>::call)},
    {kParticlesSetProcessMaterial, "particles_set_process_material", as_ptr(&AttachmentThunk<kParticlesSetProcessMaterial, &hook_particles_set_process_material>::call)},
    {kParticlesSetFixedFps, "particles_set_fixed_fps", as_ptr(&AttachmentThunk<kParticlesSetFixedFps, &hook_particles_set_fixed_fps>::call)},
    {kParticlesSetInterpolate, "particles_set_interpolate", as_ptr(&AttachmentThunk<kParticlesSetInterpolate, &hook_particles_set_interpolate>::call)},
    {kParticlesSetFractionalDelta, "particles_set_fractional_delta", as_ptr(&AttachmentThunk<kParticlesSetFractionalDelta, &hook_particles_set_fractional_delta>::call)},
    {kParticlesSetCollisionBaseSize, "particles_set_collision_base_size", as_ptr(&AttachmentThunk<kParticlesSetCollisionBaseSize, &hook_particles_set_collision_base_size>::call)},
    {kParticlesSetSeed, "particles_set_seed", as_ptr(&AttachmentThunk<kParticlesSetSeed, &hook_particles_set_seed>::call)},
    {kParticlesSetTransformAlign, "particles_set_transform_align", as_ptr(&AttachmentThunk<kParticlesSetTransformAlign, &hook_particles_set_transform_align>::call)},
    {kParticlesSetTrails, "particles_set_trails", as_ptr(&AttachmentThunk<kParticlesSetTrails, &hook_particles_set_trails>::call)},
    {kParticlesSetTrailBindPoses, "particles_set_trail_bind_poses", as_ptr(&AttachmentThunk<kParticlesSetTrailBindPoses, &hook_particles_set_trail_bind_poses>::call)},
    {kParticlesRequestProcess, "particles_request_process", as_ptr(&AttachmentThunk<kParticlesRequestProcess, &hook_particles_request_process>::call)},
    {kParticlesRestart, "particles_restart", as_ptr(&AttachmentThunk<kParticlesRestart, &hook_particles_restart>::call)},
    {kParticlesSetSubemitter, "particles_set_subemitter", as_ptr(&AttachmentThunk<kParticlesSetSubemitter, &hook_particles_set_subemitter>::call)},
    {kParticlesEmit, "particles_emit", as_ptr(&AttachmentThunk<kParticlesEmit, &hook_particles_emit>::call)},
    {kParticlesSetDrawOrder, "particles_set_draw_order", as_ptr(&AttachmentThunk<kParticlesSetDrawOrder, &hook_particles_set_draw_order>::call)},
    {kParticlesSetDrawPasses, "particles_set_draw_passes", as_ptr(&AttachmentThunk<kParticlesSetDrawPasses, &hook_particles_set_draw_passes>::call)},
    {kParticlesSetDrawPassMesh, "particles_set_draw_pass_mesh", as_ptr(&AttachmentThunk<kParticlesSetDrawPassMesh, &hook_particles_set_draw_pass_mesh>::call)},
    {kParticlesSetEmissionTransform, "particles_set_emission_transform", as_ptr(&AttachmentThunk<kParticlesSetEmissionTransform, &hook_particles_set_emission_transform>::call)},
    {kParticlesSetEmitterVelocity, "particles_set_emitter_velocity", as_ptr(&AttachmentThunk<kParticlesSetEmitterVelocity, &hook_particles_set_emitter_velocity>::call)},
    {kParticlesSetInterpToEnd, "particles_set_interp_to_end", as_ptr(&AttachmentThunk<kParticlesSetInterpToEnd, &hook_particles_set_interp_to_end>::call)},
    {kSetUseIdentityTransform, "canvas_item_set_use_identity_transform", as_ptr(&AttachmentThunk<kSetUseIdentityTransform, &hook_set_use_identity_transform>::call)},
    {kTextureSetSizeOverride, "texture_set_size_override", as_ptr(&AttachmentThunk<kTextureSetSizeOverride, &hook_texture_set_size_override>::call)},
    {kTextureProxyCreate, "texture_proxy_create", as_ptr(&AttachmentThunk<kTextureProxyCreate, &hook_texture_proxy_create>::call)},
    {kTextureProxyUpdate, "texture_proxy_update", as_ptr(&AttachmentThunk<kTextureProxyUpdate, &hook_texture_proxy_update>::call)},
    {kViewportCreate, "viewport_create", as_ptr(&AttachmentThunk<kViewportCreate, &hook_viewport_create>::call)},
    {kViewportSetSize, "viewport_set_size", as_ptr(&AttachmentThunk<kViewportSetSize, &hook_viewport_set_size>::call)},
    {kViewportSetActive, "viewport_set_active", as_ptr(&AttachmentThunk<kViewportSetActive, &hook_viewport_set_active>::call)},
    {kViewportSetParentViewport, "viewport_set_parent_viewport", as_ptr(&AttachmentThunk<kViewportSetParentViewport, &hook_viewport_set_parent_viewport>::call)},
    {kViewportSetCanvasCullMask, "viewport_set_canvas_cull_mask", as_ptr(&AttachmentThunk<kViewportSetCanvasCullMask, &hook_viewport_set_canvas_cull_mask>::call)},
    {kViewportSetUpdateMode, "viewport_set_update_mode", as_ptr(&AttachmentThunk<kViewportSetUpdateMode, &hook_viewport_set_update_mode>::call)},
    {kViewportSetClearMode, "viewport_set_clear_mode", as_ptr(&AttachmentThunk<kViewportSetClearMode, &hook_viewport_set_clear_mode>::call)},
    {kViewportGetTexture, "viewport_get_texture", as_ptr(&AttachmentThunk<kViewportGetTexture, &hook_viewport_get_texture>::call)},
    {kViewportSetDisable3d, "viewport_set_disable_3d", as_ptr(&AttachmentThunk<kViewportSetDisable3d, &hook_viewport_set_disable_3d>::call)},
    {kViewportSetDisable2d, "viewport_set_disable_2d", as_ptr(&AttachmentThunk<kViewportSetDisable2d, &hook_viewport_set_disable_2d>::call)},
    {kViewportAttachCamera, "viewport_attach_camera", as_ptr(&AttachmentThunk<kViewportAttachCamera, &hook_viewport_attach_camera>::call)},
    {kViewportSetScenario, "viewport_set_scenario", as_ptr(&AttachmentThunk<kViewportSetScenario, &hook_viewport_set_scenario>::call)},
    {kViewportSetTransparentBackground, "viewport_set_transparent_background", as_ptr(&AttachmentThunk<kViewportSetTransparentBackground, &hook_viewport_set_transparent_background>::call)},
    {kViewportSetUseHdr2d, "viewport_set_use_hdr_2d", as_ptr(&AttachmentThunk<kViewportSetUseHdr2d, &hook_viewport_set_use_hdr_2d>::call)},
    {kViewportSetSnap2dTransformsToPixel, "viewport_set_snap_2d_transforms_to_pixel", as_ptr(&AttachmentThunk<kViewportSetSnap2dTransformsToPixel, &hook_viewport_set_snap_2d_transforms_to_pixel>::call)},
    {kViewportSetSnap2dVerticesToPixel, "viewport_set_snap_2d_vertices_to_pixel", as_ptr(&AttachmentThunk<kViewportSetSnap2dVerticesToPixel, &hook_viewport_set_snap_2d_vertices_to_pixel>::call)},
    {kViewportSetMsaa2d, "viewport_set_msaa_2d", as_ptr(&AttachmentThunk<kViewportSetMsaa2d, &hook_viewport_set_msaa_2d>::call)},
    {kInstanceSetScenario, "instance_set_scenario", as_ptr(&AttachmentThunk<kInstanceSetScenario, &hook_instance_set_scenario>::call)},
};

#if SCENEWIRE_DEV_PATHS
const char *hook_name(HookId id) { return kSpecs[id].name; }
#endif
static_assert(sizeof(kSpecs) / sizeof(kSpecs[0]) == kHookCount, "one spec per hook id");

// --- JSON --------------------------------------------------------------------

void write_vector2_array(JsonWriter *json, const std::vector<Point2> &points, bool bits) {
  json->array_begin();
  for (const Point2 &point : points) {
    json->array_begin();
    if (bits) {
      json->float32_bits(point.x).float32_bits(point.y);
    } else {
      json->float32(point.x).float32(point.y);
    }
    json->array_end();
  }
  json->array_end();
}

void write_color_array(JsonWriter *json, const std::vector<Color> &colors, bool bits) {
  json->array_begin();
  for (const Color &color : colors) {
    json->array_begin();
    if (bits) {
      json->float32_bits(color.r)
          .float32_bits(color.g)
          .float32_bits(color.b)
          .float32_bits(color.a);
    } else {
      json->float32(color.r).float32(color.g).float32(color.b).float32(color.a);
    }
    json->array_end();
  }
  json->array_end();
}

void write_image_captures(JsonWriter *json, const std::vector<ImageCapture> &captures,
                          bool with_layer) {
  json->array_begin();
  for (const ImageCapture &capture : captures) {
    json->object_begin();
    json->field("rid", std::to_string(capture.rid));
    json->field("frame", static_cast<int64_t>(capture.frame));
    if (with_layer) {
      json->field("layer", capture.layer);
    }
    json->field("width", capture.width);
    json->field("height", capture.height);
    json->field("format", capture.format);
    json->field("data_size", capture.data_size);
    json->field("details", capture.details);
    json->object_end();
  }
  json->array_end();
}

// "name": [floats...] and "name_bits": ["0x........", ...].
void write_floats(JsonWriter *json, const std::string &name, const float *values, size_t count) {
  json->key(name).array_begin();
  for (size_t i = 0; i < count; ++i) {
    json->float32(values[i]);
  }
  json->array_end();
  json->key(name + "_bits").array_begin();
  for (size_t i = 0; i < count; ++i) {
    json->float32_bits(values[i]);
  }
  json->array_end();
}

template <typename T>
void write_floats(JsonWriter *json, const std::string &name, const T &value) {
  static_assert(sizeof(T) % sizeof(float) == 0, "a float aggregate");
  float values[sizeof(T) / sizeof(float)];
  std::memcpy(values, &value, sizeof(T));
  write_floats(json, name, values, sizeof(T) / sizeof(float));
}

void write_rid(JsonWriter *json, const std::string &name, uint64_t rid) {
  json->field(name, std::to_string(rid));
}

void write_seen(JsonWriter *json, const Seen &seen) {
  json->field("calls", static_cast<int64_t>(seen.calls));
  json->field("first_frame", static_cast<int64_t>(seen.first_frame));
  json->field("last_frame", static_cast<int64_t>(seen.last_frame));
}

std::string hex_bytes(const uint8_t *data, size_t size) {
  static const char kDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(size * 2);
  for (size_t i = 0; i < size; ++i) {
    out.push_back(kDigits[data[i] >> 4]);
    out.push_back(kDigits[data[i] & 0xf]);
  }
  return out;
}

enum class GeometryKind { kTriangleArray, kPrimitive, kPolyline, kMultiline };

void write_geometry(JsonWriter *json, const GeometryEntry &e, GeometryKind kind) {
  json->object_begin();
  write_rid(json, "item", e.item);
  if (kind == GeometryKind::kTriangleArray) {
    json->key("indices").array_begin();
    for (int32_t index : e.indices) {
      json->integer(index);
    }
    json->array_end();
    json->field("indices_total", e.indices_total);
  }
  json->key("points");
  write_vector2_array(json, e.points, false);
  json->key("point_bits");
  write_vector2_array(json, e.points, true);
  json->field("points_total", e.points_total);
  json->key("colors");
  write_color_array(json, e.colors, false);
  json->key("color_bits");
  write_color_array(json, e.colors, true);
  json->field("colors_total", e.colors_total);
  if (kind != GeometryKind::kPolyline && kind != GeometryKind::kMultiline) {
    json->key("uvs");
    write_vector2_array(json, e.uvs, false);
    json->key("uv_bits");
    write_vector2_array(json, e.uvs, true);
    json->field("uvs_total", e.uvs_total);
    write_rid(json, "texture", e.texture);
  }
  if (kind == GeometryKind::kTriangleArray) {
    json->field("bones_total", e.bones_total);
    json->field("weights_total", e.weights_total);
    json->field("count", e.count);
  }
  if (kind == GeometryKind::kPolyline || kind == GeometryKind::kMultiline) {
    write_floats(json, "width", &e.width, 1);
    json->field("antialiased", e.antialiased);
  }
  write_seen(json, e.seen);
  json->object_end();
}

template <typename Entry, typename Writer>
void write_log(JsonWriter *json, const char *name, const Log<Entry> &log, Writer writer) {
  json->key(name).array_begin();
  for (const Entry &entry : log.entries) {
    json->object_begin();
    writer(json, entry);
    write_seen(json, entry.seen);
    json->object_end();
  }
  json->array_end();
}

void write_aabb(JsonWriter *json, const AABB &aabb) { write_floats(json, "aabb", aabb); }

void write_region(JsonWriter *json, const PodEntry<RegionKey> &entry) {
  const RegionKey &k = entry.key;
  write_rid(json, "mesh", k.mesh);
  json->field("surface", static_cast<int64_t>(k.surface));
  json->field("offset", static_cast<int64_t>(k.offset));
  json->field("data_size", k.data_size);
  json->field("head_hex", hex_bytes(k.head, k.head_size));
}

// Copies every log under the mutex so serialising never races a hook.
struct Snapshot {
  std::vector<RectCapture> rects;
  std::vector<PolygonCapture> polygons;
  std::vector<ImageCapture> creates;
  std::vector<ImageCapture> updates;
  Log<GeometryEntry> triangle_arrays, primitives, polylines;
  Log<PodEntry<NinePatchKey>> nine_patches;
  Log<PodEntry<LineKey>> lines;
  Log<PodEntry<CircleKey>> circles;
  Log<PodEntry<ItemTransformKey>> add_set_transforms, set_transforms;
  Log<PodEntry<ItemColorKey>> set_modulates;
  Log<PodEntry<AddMeshKey>> add_meshes;
  Log<PodEntry<RidTripleKey>> add_multimeshes, canvas_item_creates, canvas_item_clears,
      set_materials, mesh_creates, mesh_clears, shader_creates, shader_codes, material_params;
  Log<PodEntry<MeshSurfaceKey>> mesh_surfaces;
  Log<PodEntry<RegionKey>> vertex_regions, attribute_regions;
  Log<PodEntry<MeshAabbKey>> mesh_aabbs;
  Log<PodEntry<RidTripleKey>> frees, viewport_attaches, canvas_creates, set_parents;
  Log<PodEntry<ViewportCanvasTransformKey>> viewport_canvas_transforms;
  Log<PodEntry<ItemValueKey>> set_visibles, set_clips, set_visibility_layers, set_z_indices,
      set_draw_indices, set_z_as_relatives, set_draw_behinds;
  // calibrator 5
  Log<PodEntry<TextureRectKey>> texture_rects;
  Log<PodEntry<TextureRectRegionKey>> texture_rect_regions;
  Log<PodEntry<RidTripleKey>> placeholder_creates, texture_replaces, canvas_texture_creates;
  Log<PodEntry<ItemValueKey>> viewport_texture_filters, viewport_texture_repeats,
      canvas_texture_filters, canvas_texture_repeats, item_texture_filters, item_texture_repeats;
  Log<PodEntry<ChannelKey>> canvas_texture_channels;
  Log<PodEntry<MsdfRectKey>> msdf_rects;
  Log<PodEntry<LcdRectKey>> lcd_rects;
  Log<PodEntry<ItemCustomRectKey>> set_custom_rects;
  Log<PodEntry<ItemColorKey>> set_self_modulates;
  // calibrator 6
  Log<PodEntry<ItemValueKey>> clip_ignores;
  // calibrator 7
  Log<PodEntry<RidTripleKey>> mesh_create_from_surfaces_calls;
  Log<PodEntry<RegionKey>> skin_regions, index_regions;
  Log<PodEntry<ItemValueKey>> mesh_surface_removes;
  Log<GeometryEntry> multilines;
  Log<PodEntry<RidTripleKey>> add_particles;
  Log<PodEntry<AnimationSliceKey>> animation_slices;
  Log<PodEntry<RidTripleKey>> attach_skeletons;
  // calibrator 8
  Log<PodEntry<RidTripleKey>> shader_create_calls, material_create_calls, material_set_shaders,
      set_instance_shader_parameters, canvas_light_attaches;
  Log<PodEntry<ShaderDefaultTextureKey>> shader_default_textures;
  Log<PodEntry<MaterialShaderKey>> material_create_from_shader_calls;
  Log<PodEntry<ItemColorKey>> canvas_set_modulates;
  Log<PodEntry<ItemValueKey>> set_use_parent_materials;
  // calibrator 9
  Log<PodEntry<RidTripleKey>> viewport_remove_canvases;
  Log<PodEntry<ViewportTransformKey>> viewport_global_canvas_transforms;
  Log<PodEntry<CanvasStackingKey>> canvas_stackings;
  Log<PodEntry<CanvasItemMirroringKey>> canvas_item_mirrorings;
  Log<PodEntry<CanvasItemRepeatKey>> canvas_item_repeats;
  Log<PodEntry<CanvasParentKey>> canvas_set_parents;
};

Snapshot take_snapshot() {
  Snapshot s;
  std::lock_guard<std::mutex> lock(g_mutex);
  s.rects = g_rects;
  s.polygons = g_polygons;
  s.creates = g_creates;
  s.updates = g_updates;
  s.triangle_arrays = g_triangle_arrays;
  s.primitives = g_primitives;
  s.polylines = g_polylines;
  s.nine_patches = g_nine_patches;
  s.lines = g_lines;
  s.circles = g_circles;
  s.add_set_transforms = g_add_set_transforms;
  s.set_transforms = g_set_transforms;
  s.set_modulates = g_set_modulates;
  s.add_meshes = g_add_meshes;
  s.add_multimeshes = g_add_multimeshes;
  s.canvas_item_creates = g_canvas_item_creates;
  s.canvas_item_clears = g_canvas_item_clears;
  s.set_materials = g_set_materials;
  s.mesh_creates = g_mesh_creates;
  s.mesh_surfaces = g_mesh_surfaces;
  s.vertex_regions = g_vertex_regions;
  s.attribute_regions = g_attribute_regions;
  s.mesh_clears = g_mesh_clears;
  s.mesh_aabbs = g_mesh_aabbs;
  s.shader_creates = g_shader_creates;
  s.shader_codes = g_shader_codes;
  s.material_params = g_material_params;
  s.frees = g_frees;
  s.viewport_attaches = g_viewport_attaches;
  s.viewport_canvas_transforms = g_viewport_canvas_transforms;
  s.canvas_creates = g_canvas_creates;
  s.set_parents = g_set_parents;
  s.set_visibles = g_set_visibles;
  s.set_clips = g_set_clips;
  s.set_custom_rects = g_set_custom_rects;
  s.set_self_modulates = g_set_self_modulates;
  s.set_visibility_layers = g_set_visibility_layers;
  s.set_z_indices = g_set_z_indices;
  s.set_draw_indices = g_set_draw_indices;
  s.set_z_as_relatives = g_set_z_as_relatives;
  s.set_draw_behinds = g_set_draw_behinds;
  s.texture_rects = g_texture_rects;
  s.texture_rect_regions = g_texture_rect_regions;
  s.placeholder_creates = g_placeholder_creates;
  s.texture_replaces = g_texture_replaces;
  s.canvas_texture_creates = g_canvas_texture_creates;
  s.viewport_texture_filters = g_viewport_texture_filters;
  s.viewport_texture_repeats = g_viewport_texture_repeats;
  s.canvas_texture_filters = g_canvas_texture_filters;
  s.canvas_texture_repeats = g_canvas_texture_repeats;
  s.item_texture_filters = g_item_texture_filters;
  s.item_texture_repeats = g_item_texture_repeats;
  s.canvas_texture_channels = g_canvas_texture_channels;
  s.msdf_rects = g_msdf_rects;
  s.lcd_rects = g_lcd_rects;
  s.clip_ignores = g_clip_ignores;
  s.mesh_create_from_surfaces_calls = g_mesh_create_from_surfaces_calls;
  s.skin_regions = g_skin_regions;
  s.index_regions = g_index_regions;
  s.mesh_surface_removes = g_mesh_surface_removes;
  s.multilines = g_multilines;
  s.add_particles = g_add_particles;
  s.animation_slices = g_animation_slices;
  s.attach_skeletons = g_attach_skeletons;
  s.shader_create_calls = g_shader_create_calls;
  s.shader_default_textures = g_shader_default_textures;
  s.material_create_calls = g_material_create_calls;
  s.material_create_from_shader_calls = g_material_create_from_shader_calls;
  s.material_set_shaders = g_material_set_shaders;
  s.canvas_set_modulates = g_canvas_set_modulates;
  s.set_use_parent_materials = g_set_use_parent_materials;
  s.set_instance_shader_parameters = g_set_instance_shader_parameters;
  s.canvas_light_attaches = g_canvas_light_attaches;
  s.viewport_remove_canvases = g_viewport_remove_canvases;
  s.viewport_global_canvas_transforms = g_viewport_global_canvas_transforms;
  s.canvas_stackings = g_canvas_stackings;
  s.canvas_item_mirrorings = g_canvas_item_mirrorings;
  s.canvas_item_repeats = g_canvas_item_repeats;
  s.canvas_set_parents = g_canvas_set_parents;
  return s;
}

}  // namespace

void hooks_init_image_binds() {
  if (g_image_binds.resolved) {
    return;
  }
  g_image_binds.resolved = true;
  // Hashes from `extension_api.json` of Godot 4.5.1 (Image is a stable API).
  g_image_binds.get_width = method_bind("Image", "get_width", 3905245786LL);
  g_image_binds.get_height = method_bind("Image", "get_height", 3905245786LL);
  g_image_binds.get_format = method_bind("Image", "get_format", 3847873762LL);
  g_image_binds.get_data_size = method_bind("Image", "get_data_size", 3905245786LL);
  g_image_binds.available = g_image_binds.get_width != nullptr &&
                            g_image_binds.get_height != nullptr &&
                            g_image_binds.get_format != nullptr &&
                            g_image_binds.get_data_size != nullptr;
  // Gate 2 (G2a): has_mipmaps (hash from the same dump) and the image_ptr
  // interface function complete what a payload copy needs.
  g_image_binds.has_mipmaps = method_bind("Image", "has_mipmaps", 36873697LL);
  // G8kw: optional; without it a texture worker is never used (the copy stays synchronous).
  g_image_binds.duplicate = method_bind("Resource", "duplicate", 482882304LL);
  g_image_binds.texture_2d_get = method_bind("RenderingServer", "texture_2d_get", 4206205781LL);
  g_image_binds.payload_available = g_image_binds.available &&
                                    g_image_binds.has_mipmaps != nullptr &&
                                    g_iface.image_ptr != nullptr;
}

bool hooks_image_details_available() { return g_image_binds.available; }

bool hooks_release_placeholder_create(std::string *why) {
  hooks_init_image_binds();
  if (rs::texture_release_placeholder() != nullptr) {
    return true;
  }
  // Image.create_empty(int, int, bool, Image.Format), static; the hash from 4.5.1's
  // `godot --dump-extension-api`. ptrcall passes int and enum arguments as int64, bool as one byte.
  GDExtensionMethodBindPtr bind = method_bind("Image", "create_empty", 986942177LL);
  if (bind == nullptr) {
    *why = "Image.create_empty bind unavailable";
    return false;
  }
  const int64_t width = 1;
  const int64_t height = 1;
  const uint8_t mipmaps = 0;
  const int64_t format = 0;  // Image::FORMAT_L8; create_empty zero-fills (the evictor's [0])
  const void *args[] = {&width, &height, &mipmaps, &format};
  auto *holder = new RefHolder();
  if (!holder->call_args(bind, nullptr, args) || holder->object() == nullptr) {
    delete holder;
    *why = "Image.create_empty returned no Image";
    return false;
  }
  Ref ref{holder->object()};
  const ImageFacts facts = read_image(&ref);
  if (!facts.ok || facts.width != 1 || facts.height != 1 || facts.format != format ||
      facts.data_size != 1) {
    delete holder;
    *why = "Image.create_empty made no 1x1 L8 image";
    return false;
  }
  g_release_placeholder = holder;
  rs::texture_release_set_placeholder(holder->object());
  return true;
}

void hooks_release_placeholder_drop() {
  rs::texture_release_set_placeholder(nullptr);
  delete g_release_placeholder;  // ~RefHolder drops the reference
  g_release_placeholder = nullptr;
}

bool hooks_image_payload_available() { return g_image_binds.payload_available; }

#if SCENEWIRE_DEV_PATHS
void hooks_set_validation_log(bool on) { g_validation_logs = on; }
#endif

bool hooks_validation_log() { return g_validation_logs; }

OffmainGuard::OffmainGuard(bool enabled, const char *test_site) {
  if (std::this_thread::get_id() == g_main_thread) return;
  previous_standby_ = t_offmain_standby;
  if (t_offmain_standby) {
    standby_ = true;
  } else if (enabled && (rs::mirror_enabled() || rs::resource_log().active())) {
    // Pairs subsequent seq_cst arm-flag reads with disarm's flag clears and counter poll.
    g_offmain_inflight.fetch_add(1, std::memory_order_seq_cst);
    counted_ = true;
  } else {
    standby_ = true;
    if (!g_test_standby_view_off) t_offmain_standby = true;
  }
  const auto ms = g_test_admission_delay_ms.load(std::memory_order_relaxed);
  if (ms != 0) {
    if (counted_) ++t_test_counted_depth;
    if (test_site != nullptr) {
      const char *dir = grc::rs::env("GRC_EVIDENCE_DIR");
      const std::string stem = std::string("admission-") + test_site;
#if SCENEWIRE_DEV_PATHS
      if (dir != nullptr) write_file(path_join(dir, stem + ".json"),
          counted_ ? "{\"counted\":true}" : "{\"counted\":false}");
#endif
      // The fixture releases this hold explicitly; the delay is a bounded fallback on failure.
      for (uint32_t elapsed = 0; elapsed < ms; ++elapsed) {
        if (dir != nullptr) {
          FILE *release = grc::rs::open_file(path_join(dir, stem + ".release"), "r");
          if (release != nullptr) { std::fclose(release); break; }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
  }
}
OffmainGuard::~OffmainGuard() {
  if (standby_) t_offmain_standby = previous_standby_;
  if (counted_) {
    if (g_test_admission_delay_ms.load(std::memory_order_relaxed) != 0) --t_test_counted_depth;
    g_offmain_inflight.fetch_sub(1, std::memory_order_release);
  }
}
bool hooks_offmain_standby() { return t_offmain_standby; }
uint64_t hooks_test_uncounted_accesses() {
  return g_test_uncounted_accesses.load(std::memory_order_relaxed);
}
bool hooks_test_freed_registered() {
  rs::RegistryKind kind;
  const auto rid = g_test_held_free.load(std::memory_order_relaxed);
  return rid != 0 && rs::registry_lookup(rid, &kind);
}
bool hooks_test_inflight_delay(std::unique_lock<std::mutex> *guard) {
  return test_reader_delay(g_test_materialize_delay_ms.load(std::memory_order_relaxed), guard);
}
std::unique_lock<std::mutex> hooks_test_arm_release() {
  if (g_test_inflight_delay_ms.load(std::memory_order_relaxed) == 0 &&
      g_test_materialize_delay_ms.load(std::memory_order_relaxed) == 0) return {};
  std::unique_lock<std::mutex> guard(g_test_reader_mutex);
  ++g_test_released_generation;
#if SCENEWIRE_DEV_PATHS
  g_test_readers_after_release[g_test_released_generation] = 0;
  test_reader_evidence();
#endif
  return guard;
}
int hooks_offmain_inflight() { return g_offmain_inflight.load(std::memory_order_seq_cst); }

void hooks_set_main_thread() { g_main_thread = std::this_thread::get_id(); }

void hooks_set_resource_policy(const rs::FormatPolicy &formats, uint64_t max_payload_bytes) {
  g_resource_policy.formats = formats;
  g_resource_policy.max_payload_bytes = max_payload_bytes;
}

void hooks_set_texture_workers(const rs::TextureWorkerConfig &config) {
  g_texture_worker_min_bytes.store(config.min_bytes, std::memory_order_release);
  g_texture_workers.store(config.workers, std::memory_order_release);
}

void hooks_set_frame(uint64_t frame) { g_frame.store(frame, std::memory_order_relaxed); }

void hooks_set_log_frame(uint64_t frame) { g_log_frame.store(frame, std::memory_order_relaxed); }

uint64_t hooks_current_frame() { return g_frame.load(std::memory_order_relaxed); }

bool hooks_multimesh_planned() { return g_multimesh_hooked; }

bool hooks_particles_planned() { return g_particles_hooked; }

void hooks_set_viewports(bool enabled, bool no_adjacency) {
  g_viewports_enabled = enabled;
  g_viewport_no_adjacency = no_adjacency;
}

bool hooks_viewports_planned() { return g_viewports_hooked; }

void hooks_set_viewports_live(bool live) {
  g_viewports_live.store(live && g_viewports_hooked, std::memory_order_relaxed);
}

bool hooks_viewports_live() { return g_viewports_live.load(std::memory_order_relaxed); }

// VS2: the adoption and node-route taps that mint or re-version texture ids, through the mirror and
// the hook log together under the texture order lock, as every identity tap is.
void hooks_adopt_viewport(const rs::Mirror::AdoptedViewport &viewport, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().adopt_viewport(viewport, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().viewport_adopt(tap_context(), viewport.rid, viewport.default_proxy);
  }
}

void hooks_adopt_proxy(uint64_t proxy, uint64_t base, uint64_t viewport, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().adopt_proxy(proxy, base, viewport, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().proxy_adopt(tap_context(), proxy, base, viewport);
  }
}

void hooks_seed_mirror_scenarios(uint64_t frame) {
  if (!streaming() || !g_viewports_live.load(std::memory_order_relaxed)) return;
  std::vector<std::pair<uint64_t, uint64_t>> members;
  // Held across the mirror call (g_scenario_mutex, then the mirror's; no path takes them the other
  // way): a concurrent instance tap either lands in the copy or reaches the mirror after the seed,
  // whose merge never overrides a membership the mirror's own tap already holds.
  std::lock_guard<std::mutex> lock(g_scenario_mutex);
  members.assign(g_instance_scenario.begin(), g_instance_scenario.end());
  mirror().seed_scenario_instances(members, frame);
}

bool hooks_scenario_has_instance(uint64_t scenario) {
  std::lock_guard<std::mutex> lock(g_scenario_mutex);
  return scenario != 0 && g_scenario_instances.count(scenario) != 0;
}

void hooks_adopt_placeholder(uint64_t rid, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().adopt_placeholder(rid, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().placeholder_adopt(tap_context(), rid);
  }
}

void hooks_proxy_node_route_result(uint64_t proxy, uint64_t viewport, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().proxy_node_route_result(proxy, viewport, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().proxy_node_route(tap_context(), proxy, viewport);
  }
}

void hooks_adopt_viewport_texture(uint64_t viewport, uint64_t rt, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().viewport_get_texture(viewport, rt, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().viewport_get_texture(tap_context(), viewport, rt, false);
  }
}

void hooks_reresolve_proxy(uint64_t proxy, uint64_t base, uint64_t viewport, uint64_t frame) {
  OffmainGuard inflight;
  if (inflight.standby() || !streaming()) return;
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;
  mirror().texture_proxy_update(proxy, base, viewport, frame);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    resources().texture_proxy_update(tap_context(), proxy, base, viewport, false);
  }
}

void hooks_set_shader_time_carried(bool carried) {
  g_shader_time_carried.store(carried, std::memory_order_relaxed);
}

static bool adopt_texture_body(uint64_t rid, const rs::PayloadCopy &copy, rs::PayloadPtr bytes,
                                const rs::TextureJobPtr &job, rs2::AdoptedContent content,
                                const char *source, int64_t source_format,
                                int64_t source_data_bytes, bool *decoded) {
  std::lock_guard<std::mutex> order(g_texture_order);
  if (mirror().knows_texture(rid)) {
    return false;  // a loader thread created or adopted it meanwhile
  }
  mirror().texture_adopt(rid, copy, std::move(bytes), content, current_frame(), job);
  adopt_size_override(rid);
  resources().texture_adopt(tap_context(), rid, copy,
                            content == rs2::AdoptedContent::Current ? "current" : "creation",
                            source, job);
  // An adopted tier texture keeps its dummy copy until a later release; account for its bytes.
  if ((rs::texture_release_flags() & rs::kReleaseActive) != 0 && rs::release_tier(source_format)) {
    rs::note_kept_adopted(source_data_bytes);
  }
  if (decoded != nullptr) {
    *decoded = copy.status == "ok" && copy.source_format >= 0;
  }
  return true;
}

bool hooks_adopt_texture(uint64_t rid, void *image_object, rs2::AdoptedContent content,
                         const char *source, bool *decoded) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (decoded != nullptr) {
    *decoded = false;
  }
  if (rid == 0 || image_object == nullptr || !streaming() || !log_active()) {
    return false;
  }
  const uint64_t t_hook = now_ns();
  Ref image{image_object};
  const ImageFacts facts = read_image(&image);
  rs::PayloadPtr bytes;
  rs::TextureJobPtr job;
  rs::PayloadCopy copy = copy_payload(facts, &image, &bytes, &job);
  if (job != nullptr) {
    copy.hook_ns = static_cast<int64_t>(now_ns() - t_hook);
  }
  return adopt_texture_body(rid, copy, std::move(bytes), job, content, source,
                            facts.format, facts.data_size, decoded);
}

rs::PayloadCopy hooks_flipbook_texture_copy(void *image_object, rs::PayloadPtr *bytes,
                                            rs::TextureJobPtr *job) {
  if (!image_object) return {};
  Ref image{image_object};
  return copy_payload(read_image(&image), &image, bytes, job);
}

bool hooks_warm_texture(void *image_object, rs::WarmBody *out) {
  if (image_object == nullptr) return false;
  Ref image{image_object};
  const ImageFacts facts = read_image(&image);
  out->copy = copy_payload(facts, &image, &out->bytes, &out->job, &out->task);
  out->source_format = facts.format;
  out->source_data_bytes = facts.data_size;
  return true;
}

bool hooks_adopt_texture_warm(uint64_t rid, rs::WarmBody body, rs2::AdoptedContent content,
                              const char *source, bool *decoded) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (decoded != nullptr) *decoded = false;
  if (rid == 0 || !streaming() || !log_active()) return false;
  return adopt_texture_body(rid, body.copy, std::move(body.bytes), body.job, content, source,
                            body.source_format, body.source_data_bytes, decoded);
}

bool hooks_warm_promote(const std::shared_ptr<rs::WarmTaskBase> &task) {
  return task != nullptr && task->claim.state() == rs::WarmClaim::kQueued &&
         rs::texture_worker_pool().submit_front([task] { task->run(); }, false);
}

bool hooks_adopt_mesh(uint64_t rid, const std::vector<rs::AdoptSurface> &surfaces,
                      const float custom_aabb[6]) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming() || !log_active()) {
    return false;
  }
  std::vector<MeshSurfaceBuffer> buffers;
  std::vector<rs::MeshSurfaceInput> inputs;
  std::vector<rs::MeshSurfaceCopy> copies;
  for (const rs::AdoptSurface &a : surfaces) {
    SurfaceView v;
    v.primitive = a.primitive;
    v.format = a.format;
    v.vertex_count = a.vertex_count;
    v.index_count = a.index_count;
    v.aabb = AABB{{a.aabb[0], a.aabb[1], a.aabb[2]}, {a.aabb[3], a.aabb[4], a.aabb[5]}};
    v.uv_scale = Vector4{a.uv_scale[0], a.uv_scale[1], a.uv_scale[2], a.uv_scale[3]};
    v.vertex = a.vertex;
    v.vertex_bytes = a.vertex_bytes;
    v.attribute = a.attribute;
    v.attribute_bytes = a.attribute_bytes;
    v.skin = a.skin;
    v.skin_bytes = a.skin_bytes;
    v.index = a.index;
    v.index_bytes = a.index_bytes;
    v.blend_shape_bytes = a.blend_shape_bytes;
    MeshSurfaceBuffer buffer;
    rs::MeshSurfaceInput input;
    input.copy = copy_mesh_surface(v, &buffer, &input.bytes);
    copies.push_back(input.copy);
    inputs.push_back(std::move(input));
    buffers.push_back(std::move(buffer));
  }
  std::array<float, 6> aabb = {custom_aabb[0], custom_aabb[1], custom_aabb[2],
                               custom_aabb[3], custom_aabb[4], custom_aabb[5]};
  std::lock_guard<std::mutex> order(g_texture_order);
  if (mirror().knows_mesh(rid)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  g_mesh_buffers[rid] = std::move(buffers);
  mirror().mesh_adopt(rid, inputs, aabb, current_frame());
  resources().mesh_adopt(tap_context(), rid, copies);
  return true;
}

// --- Adoption (rs_adopt.h): pre-arm shaders and materials ---------

bool hooks_reload_scope_begin() {
  if (std::this_thread::get_id() != g_main_thread || t_internal || t_reload_scope) return false;
  for (auto &rid : g_reload_temps) rid = 0;
  g_reload_temp_count = 0;
  g_reload_creates = 0;
  g_reload_frees = 0;
  g_reload_extra = 0;
  g_internal_any.fetch_add(1, std::memory_order_relaxed);
  t_reload_scope = true;
  return true;
}

void hooks_reload_scope_end(ReloadScopeCounts *out) {
  if (!t_reload_scope) return;
  t_reload_scope = false;
  g_internal_any.fetch_sub(1, std::memory_order_relaxed);
  if (out != nullptr) *out = {g_reload_creates, g_reload_frees, g_reload_extra};
}

void hooks_internal_begin(std::string *code_out, uint64_t *rid_out) {
  if (!t_internal) g_internal_any.fetch_add(1, std::memory_order_relaxed);
  t_internal = true;
  t_internal_code = code_out;
  t_internal_rid = rid_out;
}

void hooks_internal_end() {
  const bool was_internal = t_internal;
  t_internal = false;
  t_internal_code = nullptr;
  t_internal_rid = nullptr;
  if (was_internal) g_internal_any.fetch_sub(1, std::memory_order_relaxed);
}

bool hooks_adopt_multimesh(uint64_t rid, rs::Mirror::MultimeshAdopt adopt) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming()) {
    return false;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
#if SCENEWIRE_DEV_PATHS
  // The hook-log line reads only the scalars: the read-back buffer moves into the mirror.
  rs::Mirror::MultimeshAdopt facts;
  facts.instances = adopt.instances;
  facts.format = adopt.format;
  facts.colors = adopt.colors;
  facts.custom = adopt.custom;
  facts.indirect = adopt.indirect;
  facts.visible = adopt.visible;
  facts.mesh = adopt.mesh;
#endif
  const rs::Mirror::MultimeshCall r =
      mirror().multimesh_adopt(rid, std::move(adopt), current_frame());
  if (!r.known) {
    return false;
  }
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    rs::MultimeshArgs args;
    args.i64("instances", static_cast<int64_t>(facts.instances));
    args.i64("format", static_cast<int64_t>(facts.format));
    args.boolean("colors", facts.colors);
    args.boolean("custom", facts.custom);
    args.boolean("indirect", facts.indirect);
    args.i64("visible", static_cast<int64_t>(facts.visible));
    args.rid("mesh", facts.mesh);
    resources().multimesh_call(tap_context(), "multimesh_adopt", rid, r.id, r.accepted, r.version,
                               args, false);
  }
#endif
  return true;
}

bool hooks_adopt_canvas_texture(uint64_t rid, uint64_t diffuse, uint64_t normal, uint64_t specular,
                                int32_t filter, int32_t repeat) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming() || !log_active()) {
    return false;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  if (mirror().knows_texture(rid)) {
    return false;
  }
  mirror().canvas_texture_adopt(rid, diffuse, normal, specular, filter, repeat, current_frame());
  resources().canvas_texture_create(tap_context(), rid, false);
  resources().canvas_texture_set_channel(tap_context(), rid, 0, diffuse, false);
  if (normal != 0) resources().canvas_texture_set_channel(tap_context(), rid, 1, normal, false);
  if (specular != 0) resources().canvas_texture_set_channel(tap_context(), rid, 2, specular, false);
  // LAR1 (design O4, verified): the mirror's adopt carries filter and repeat, and so does the
  // resource log now, for a non-default value (a fresh CanvasTexture is DEFAULT for both).
  if (filter != 0) resources().canvas_texture_set_filter(tap_context(), rid, filter, false);
  if (repeat != 0) resources().canvas_texture_set_repeat(tap_context(), rid, repeat, false);
  return true;
}

bool hooks_adopt_particles(uint64_t rid, const rs::Mirror::ParticlesAdopt &adopt) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming()) {
    return false;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  const rs::Mirror::ParticlesCall r = mirror().particles_adopt(rid, adopt, current_frame());
  if (!r.known) {
    return false;
  }
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    rs::MultimeshArgs args;
    args.i64("restarts", static_cast<int64_t>(r.restarts));
    resources().particles_call(tap_context(), "particles_adopt", rid, r.id, r.accepted, r.version,
                               args, false);
  }
#endif
  return true;
}

void hooks_adopt_particles_subemitter(uint64_t particles, uint64_t subemitter) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (!streaming()) {
    return;
  }
  rs::Mirror::ParticlesArgs a;
  a.rid = subemitter;
  std::lock_guard<std::mutex> order(g_texture_order);
  [[maybe_unused]] const rs::Mirror::ParticlesCall r =
      mirror().particles_call(particles, PtOp::SetSubemitter, a, current_frame());
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    resources().particles_call(tap_context(), "particles_adopt_subemitter", particles, r.id,
                               r.accepted, r.version,
                               rs::MultimeshArgs().id("subemitter", r.ref_id), false);
  }
#endif
}

bool hooks_adopt_shader(uint64_t rid, const std::string &code) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming() || !log_active()) {
    return false;
  }
  rs::ShaderCodeInput input;
  input.copy = copy_shader_code_text(code, now_ns(), &input.bytes);
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming() || !log_active()) return false;
  if (mirror().knows_shader(rid)) {
    return false;
  }
  mirror().shader_adopt(rid, input, current_frame());
#if SCENEWIRE_DEV_PATHS
  if (g_test_admission_delay_ms.load(std::memory_order_relaxed) != 0) {
    const char *dir = grc::rs::env("GRC_EVIDENCE_DIR");
    if (dir != nullptr) write_file(path_join(dir, "admission-adopted-code.txt"), code);
  }
#endif
  resources().shader_create_from_code(tap_context(), rid, input.copy, false);
  return true;
}

bool hooks_adopt_shader_refused(uint64_t rid, rs2::ShaderReason reason) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming() || !log_active()) {
    return false;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming() || !log_active()) return false;
  if (mirror().knows_shader(rid)) {
    return false;
  }
  mirror().shader_adopt_refused(rid, reason, current_frame());
  resources().shader_create(tap_context(), rid, false);
  return true;
}

void hooks_adopt_default_texture(uint64_t shader, const std::string &name, uint64_t texture,
                                 int32_t index, rs::TextureProof proof) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (shader == 0 || !streaming() || !log_active()) {
    return;
  }
  rs::materialize_param_texture(texture, true, proof);
  std::lock_guard<std::mutex> order(g_texture_order);
  mirror().shader_set_default_texture_parameter(shader, name, texture, index, current_frame());
  resources().shader_set_default_texture_parameter(tap_context(), shader, name, texture, index,
                                                    false);
}

bool hooks_adopt_material(uint64_t material, uint64_t shader,
                          const std::vector<rs::AdoptParam> &params) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (material == 0 || !streaming() || !log_active()) {
    return false;
  }
  std::vector<std::pair<rs::DecodedParam, rs::MaterialParamCopy>> decoded(params.size());
  for (std::size_t i = 0; i < params.size(); ++i) {
    decoded[i].second = decode_material_param(params[i].variant, &decoded[i].first);
    if (decoded[i].first.type == "rid" && decoded[i].first.status == "ok") {
      rs::materialize_param_texture(decoded[i].first.tex_rid, false, params[i].texture_proof);
    }
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  if (mirror().knows_material(material)) {
    return false;
  }
  const uint64_t frame = current_frame();
  mirror().material_adopt(material, frame);
  resources().material_create(tap_context(), material, false);
  if (shader != 0) {
    mirror().material_set_shader(material, shader, frame);
    resources().material_set_shader(tap_context(), material, shader, false);
  }
  for (std::size_t i = 0; i < params.size(); ++i) {
    mirror().material_set_param(material, params[i].name, decoded[i].first, frame);
    resources().material_set_param(tap_context(), material, params[i].name, decoded[i].second,
                                   false);
  }
  return true;
}

void hooks_adopt_item_material(uint64_t item, uint64_t material) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (!streaming()) {
    return;
  }
  mirror().set_material(item, material, current_frame());
  if (log_active()) {
    resources().canvas_item_set_material(tap_context(), item, material);
  }
}

void hooks_adopt_material_shader(uint64_t material, uint64_t shader) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (!streaming() || !log_active()) {
    return;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  mirror().material_set_shader(material, shader, current_frame());
  resources().material_set_shader(tap_context(), material, shader, false);
}

void hooks_adopt_instance_param(uint64_t item, const std::string &name, const void *variant) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (!streaming()) {
    return;
  }
  rs::DecodedParam decoded;
  const rs::MaterialParamCopy copy = decode_material_param(variant, &decoded);
  if (decoded.type == "rid" && decoded.status == "ok") {
    rs::materialize_param_texture(decoded.tex_rid);
  }
  mirror().set_instance_shader_parameter(item, name, decoded, current_frame());
  if (log_active()) {
    resources().canvas_item_set_instance_shader_parameter(tap_context(), item, name, copy);
  }
}

bool hooks_plan(const Calibration &calib, HookPlan *plan) {
  *plan = HookPlan();
  g_planned_names.clear();
  g_omitted_names.clear();
  // the path notes are kept only under a cache directory. The
  // texture_set_path hook itself is planned always, so session.capture.hooks_planned names it.
  const char *cache_dir = grc::rs::env("GRC_TEXTURE_CACHE_DIR");
  g_path_hook_records = cache_dir != nullptr && cache_dir[0] != '\0';
  // CG1: the back-buffer hooks exist for /10's item keys only (GRC_STREAM_VERSION=10; W11b: and
  // /11, which carries them too).
  const char *stream_version = grc::rs::env("GRC_STREAM_VERSION");
  // PM5: /12 installs /10's and /11's conditional hooks too, plus the 33 particles hooks; /15 adds
  // texture_set_size_override. Every later version carries them (hook_version_plan's thresholds).
  const grc::rs::HookVersionPlan version_plan = grc::rs::hook_version_plan(stream_version);
  const bool v15_wanted = version_plan.size_override;
  const bool backbuffer_hooks_wanted = version_plan.backbuffer;
  const bool multimesh_hooks_wanted = version_plan.multimesh;
  const bool particles_hooks_wanted = version_plan.particles;
  g_canvas_group_mode_invalid.store(0);
#if SCENEWIRE_DEV_PATHS
  for (size_t i = 0; i < kHookCount; ++i) {
    g_mm_seen[i].store(0);
    g_mm_accepted[i].store(0);
    g_mm_changed[i].store(0);
    g_pt_seen[i].store(0);
    g_pt_accepted[i].store(0);
    g_pt_changed[i].store(0);
  }
#endif
  g_hooks_total = kHookCount;
  for (const HookSpec &spec : kSpecs) {
    const int64_t index = calib.slot(spec.name);
    const bool required = spec.id < kRequiredHookCount;
    g_omitted[spec.id] = false;
    g_skipped[spec.id] = false;
    if ((spec.id == kSetCopyToBackbuffer || spec.id == kSetCanvasGroupMode ||
         spec.id == kDraw) &&
        !backbuffer_hooks_wanted) {
      // CG1 (render-stream-10.md "Capture"): conditional like texture_set_path; neither planned
      // nor omitted below /10. P3-CK's draw (the shader clock) is /10's too.
      g_skipped[spec.id] = true;
      --g_hooks_total;
      continue;
    }
    if (spec.id == kTextureSetSizeOverride && !v15_wanted) {
      // render-stream-15.md: conditional like PM1's; neither planned nor omitted below /15.
      g_skipped[spec.id] = true;
      --g_hooks_total;
      continue;
    }
    if (spec.id == kSetUseIdentityTransform && !multimesh_hooks_wanted) {
      // UIT: conditional like PM1's (the /11 item key); neither planned nor omitted below /11.
      g_skipped[spec.id] = true;
      --g_hooks_total;
      continue;
    }
    if (is_multimesh_hook(spec.id) && !multimesh_hooks_wanted) {
      // PM1: conditional like CG1's; neither planned nor omitted below /11.
      g_skipped[spec.id] = true;
      --g_hooks_total;
      continue;
    }
    if (is_particles_hook(spec.id) && !particles_hooks_wanted) {
      // PM5: conditional like PM1's; neither planned nor omitted below /12.
      g_skipped[spec.id] = true;
      --g_hooks_total;
      continue;
    }
    if (is_viewport_hook(spec.id) && !g_viewports_enabled) {
      // VS2 (viewport-surfaces-design.md D3, D6): planned by capability at every version;
      // GRC_VIEWPORTS=off leaves the family neither planned nor omitted.
      g_skipped[spec.id] = true;
      --g_hooks_total;
      continue;
    }
    if (index < 0) {
      if (required) {
        if (plan->missing_required.empty()) {
          plan->missing_required = spec.name;
        }
      } else {
        g_omitted[spec.id] = true;
        plan->omitted.push_back(spec.name);
      }
      continue;
    }
    SlotReplacement replacement;
    replacement.index = static_cast<size_t>(index);
    replacement.hook = spec.hook;
    replacement.original_out = &g_original[spec.id];
    // LS1 (rs_standby.h): also installed in the standby table.
    replacement.standby = rs::standby_hook(spec.name);
    replacement.lean_hook = lean_hook(spec.id);
    plan->replacements.push_back(replacement);
    plan->planned.push_back(spec.name);
  }
  g_planned_names = plan->planned;
  g_omitted_names = plan->omitted;
  g_size_override_hooked = !g_skipped[kTextureSetSizeOverride] && !g_omitted[kTextureSetSizeOverride];
  // PM1: the /11 command needs every multimesh hook (a record that names only some of them keeps
  // canvas_item_add_multimesh `unsupported-op`, and the session's features as before PM1).
  g_multimesh_hooked = multimesh_hooks_wanted;
  for (size_t id = kFirstMultimeshHook; id <= kLastMultimeshHook; ++id) {
    g_multimesh_hooked = g_multimesh_hooked && !g_skipped[id] && !g_omitted[id];
  }
  // PM5: likewise /12's command needs every particles hook.
  g_particles_hooked = particles_hooks_wanted;
  for (size_t id = kFirstParticlesHook; id <= kLastParticlesHook; ++id) {
    g_particles_hooked = g_particles_hooked && !g_skipped[id] && !g_omitted[id];
  }
  // VS2: the family is indivisible: viewports are hooked only when every one of the twenty is
  // planned (a record lacking any slot gives the session's `unavailable`). Whether they are live
  // (/16) is set by the caller after the plan (hooks_set_viewports_live).
  g_viewports_hooked = g_viewports_enabled;
  for (size_t id = kFirstViewportHook; id <= kLastViewportHook; ++id) {
    g_viewports_hooked = g_viewports_hooked && !g_skipped[id] && !g_omitted[id];
  }
  g_viewports_live.store(false, std::memory_order_relaxed);
  // P3-CK: the shader clock sums the hooked draws' steps once the host draws (rs_shader_clock.h).
  rs::shader_clock_set_draw_hooked(!g_skipped[kDraw] && !g_omitted[kDraw]);
  return plan->missing_required.empty();
}

std::size_t hooks_release_arm() {
  std::map<uint64_t, std::vector<MeshSurfaceBuffer>> meshes;
  {
    std::lock_guard<std::mutex> order(g_texture_order);
    std::lock_guard<std::mutex> lock(g_mutex);
    meshes.swap(g_mesh_buffers);
  }
  {
    // Release the arm's cache evidence notes.
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    std::map<uint64_t, CacheNote>().swap(g_cache_notes);
    g_cache_pending.clear();
    g_set_path_calls.clear();
  }
  g_shader_time_carried.store(false, std::memory_order_relaxed);
  return meshes.size();
}

std::size_t hooks_mesh_buffers_held() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_mesh_buffers.size();
}

void hooks_set_test_inflight_delay_ms(uint32_t ms, bool materialize, bool admission) {
  g_test_admission_probe = admission && ms != 0;
  g_test_admission_delay_ms.store(admission ? ms : 0, std::memory_order_relaxed);
  const char *fault = grc::rs::env("GRC_REARM_FAULT");
  g_test_standby_view_off = admission && fault != nullptr && std::strcmp(fault, "standby-view-off") == 0;
  g_test_hot_view_off = admission && fault != nullptr && std::strcmp(fault, "hot-view-off") == 0;
  if (admission) ms = 0;
  g_test_inflight_delay_ms.store(materialize ? 0 : ms, std::memory_order_relaxed);
  g_test_materialize_delay_ms.store(materialize ? ms : 0, std::memory_order_relaxed);
}

void hooks_reset_texture_cache_notes() {
  std::lock_guard<std::mutex> lock(g_cache_mutex);
  g_cache_notes.clear();
  g_set_path_calls.clear();
  g_cache_pending.clear();
}

std::string hooks_texture_cache_json() {
  JsonWriter json;
  json.object_begin();
  json.field("schema", std::string("render-stream-texture-cache/1"));
  json.field("path_hook", !g_skipped[kTextureSetPath] && !g_omitted[kTextureSetPath]);
  json.key("textures").array_begin();
  {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    for (auto &kv : g_cache_notes) {
      resolve_note(&kv.second);
      const rs::PayloadCopy &copy = kv.second.copy;
      const std::string outcome = kv.second.job != nullptr ? std::string("pending") : copy.cache_outcome;
      json.object_begin();
      json.field("id", std::to_string(kv.first));
      const auto path = std::find_if(g_set_path_calls.rbegin(), g_set_path_calls.rend(),
                                     [&](const auto &call) { return call.first == kv.first; });
      if (path != g_set_path_calls.rend()) {
        json.field("path", path->second);
      } else {
        json.field_null("path");
      }
      if (copy.source_key.empty()) {
        json.field_null("source_key");
      } else {
        json.field("source_key", copy.source_key);
      }
      json.field("outcome", outcome);
      json.field("status", copy.status);
      json.field("hash", copy.hash);
      json.object_end();
    }
  }
  json.array_end();
  json.object_end();
  return json.take();
}

std::string hooks_plan_detail(const HookPlan &plan) {
  std::string detail = std::to_string(plan.planned.size()) + " of " +
                       std::to_string(static_cast<size_t>(g_hooks_total)) + " hooks named by the record";
  if (!plan.missing_required.empty()) {
    detail += "; required hook missing: " + plan.missing_required;
  }
  if (!plan.omitted.empty()) {
    detail += "; omitted (record predates them): ";
    for (size_t i = 0; i < plan.omitted.size(); ++i) {
      detail += (i == 0 ? "" : ",") + plan.omitted[i];
    }
  }
  return detail;
}

void hooks_attachment_release() {
  {
    std::lock_guard<std::mutex> lock(g_array_params_mutex);
    decltype(g_array_params)().swap(g_array_params);
  }
  {
    std::lock_guard<std::mutex> lock(g_scenario_mutex);
    decltype(g_instance_scenario)().swap(g_instance_scenario);
    decltype(g_scenario_instances)().swap(g_scenario_instances);
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  std::vector<RectCapture>().swap(g_rects);
  std::vector<PolygonCapture>().swap(g_polygons);
  std::vector<ImageCapture>().swap(g_creates);
  std::vector<ImageCapture>().swap(g_updates);
  auto reset = [](auto &log) {
    const auto cap = log.cap;
    log = std::remove_reference_t<decltype(log)>();
    log.cap = cap;
  };
  auto clear = [&](auto &... logs) { (reset(logs), ...); };
  clear(g_triangle_arrays, g_primitives, g_polylines,
        g_nine_patches, g_lines, g_circles,
        g_add_set_transforms, g_set_transforms, g_set_modulates,
        g_add_meshes, g_add_multimeshes, g_canvas_item_creates,
        g_canvas_item_clears, g_set_materials, g_mesh_creates,
        g_mesh_surfaces, g_vertex_regions, g_attribute_regions,
        g_mesh_clears, g_mesh_aabbs, g_shader_creates,
        g_shader_codes, g_material_params, g_frees,
        g_viewport_attaches, g_viewport_canvas_transforms, g_canvas_creates,
        g_set_parents, g_set_visibles, g_set_clips,
        g_set_custom_rects, g_set_self_modulates, g_set_visibility_layers,
        g_set_z_indices, g_set_draw_indices, g_set_z_as_relatives,
        g_set_draw_behinds, g_texture_rects, g_texture_rect_regions,
        g_placeholder_creates, g_texture_replaces, g_canvas_texture_creates,
        g_viewport_texture_filters, g_viewport_texture_repeats, g_canvas_texture_filters,
        g_canvas_texture_repeats, g_item_texture_filters, g_item_texture_repeats,
        g_canvas_texture_channels, g_msdf_rects, g_lcd_rects,
        g_clip_ignores, g_mesh_create_from_surfaces_calls, g_skin_regions,
        g_index_regions, g_mesh_surface_removes, g_multilines,
        g_add_particles, g_animation_slices, g_attach_skeletons,
        g_shader_create_calls, g_shader_default_textures, g_material_create_calls,
        g_material_create_from_shader_calls, g_material_set_shaders, g_canvas_set_modulates,
        g_set_use_parent_materials, g_set_instance_shader_parameters, g_canvas_light_attaches,
        g_viewport_remove_canvases, g_viewport_global_canvas_transforms, g_canvas_stackings,
        g_canvas_item_mirrorings, g_canvas_item_repeats, g_canvas_set_parents);
}

void hooks_lean_close() { g_lean_admission.close(); }
bool hooks_lean_drained() { return g_lean_admission.drained(); }

void hooks_attachment_close() { g_attachment_admission.close(); }
bool hooks_attachment_drained() { return g_attachment_admission.drained(); }
void hooks_attachment_open() { g_attachment_admission.open(); }
uint64_t hooks_entries() { return g_hook_entries.load(std::memory_order_relaxed); }
void hooks_attachment_reset() {
  hooks_attachment_release();
  g_canvas_group_mode_invalid.store(0, std::memory_order_relaxed);
  g_mesh_region_rehashes.store(0, std::memory_order_relaxed);
  g_hook_entries.store(0, std::memory_order_relaxed);
  for (auto &v : g_count) v.store(0, std::memory_order_relaxed);
#if SCENEWIRE_DEV_PATHS
  for (auto *array : {g_mm_seen, g_mm_accepted, g_mm_changed, g_pt_seen, g_pt_accepted, g_pt_changed})
    for (size_t i = 0; i < kHookCount; ++i) array[i].store(0, std::memory_order_relaxed);
#endif
  g_frame.store(1, std::memory_order_relaxed);
  g_log_frame.store(0, std::memory_order_relaxed);
  hooks_reset_texture_cache_notes();
}

std::map<std::string, uint64_t> hooks_method_counts() {
  std::map<std::string, uint64_t> out;
  for (const auto &spec : kSpecs) out[spec.name] = g_count[spec.id].load(std::memory_order_relaxed);
  return out;
}

uint64_t hooks_total_calls() {
  uint64_t total = 0;
  for (const std::atomic<uint64_t> &count : g_count) {
    total += count.load();
  }
  return total;
}

std::string hooks_counters_json(uint64_t frames_total, uint64_t frames_armed) {
  JsonWriter json;
  json.object_begin();
  json.field("schema", std::string("render-stream-gate-minus1-counters/1"));
  json.field("frames_total", static_cast<int64_t>(frames_total));
  json.field("frames_armed", static_cast<int64_t>(frames_armed));
  json.field("image_details_available", g_image_binds.available);
  json.field("validation_log", std::string(g_validation_logs ? "on" : "off"));  // LS0

  json.key("hooks_planned").array_begin();
  for (const std::string &name : g_planned_names) {
    json.string(name);
  }
  json.array_end();
  json.key("hooks_omitted").array_begin();
  for (const std::string &name : g_omitted_names) {
    json.string(name);
  }
  json.array_end();

  // An omitted hook's count is null: "not installed" must not read as "never called".
  json.key("counts").object_begin();
  for (const HookSpec &spec : kSpecs) {
    if (g_skipped[spec.id]) {
      continue;
    }
    if (g_omitted[spec.id]) {
      json.field_null(spec.name);
    } else {
      json.field(spec.name, static_cast<int64_t>(g_count[spec.id].load()));
    }
  }
  json.object_end();

  const Snapshot s = take_snapshot();

  json.key("captured").object_begin();
  {
    // PM7: plain-Array material parameters by name (element types, size, the form carried).
    std::lock_guard<std::mutex> lock(g_array_params_mutex);
    json.key("array_params").object_begin();
    for (const auto &param : g_array_params) {
      json.key(param.first).object_begin();
      for (const auto &form : param.second) {
        json.field(form.first, static_cast<int64_t>(form.second));
      }
      json.object_end();
    }
    json.object_end();
  }
  json.key("canvas_item_add_rect").array_begin();
  for (const RectCapture &capture : s.rects) {
    json.object_begin();
    json.field("item", std::to_string(capture.item));
    json.key("rect")
        .array_begin()
        .float32(capture.rect.position.x)
        .float32(capture.rect.position.y)
        .float32(capture.rect.size.x)
        .float32(capture.rect.size.y)
        .array_end();
    json.key("rect_bits")
        .array_begin()
        .float32_bits(capture.rect.position.x)
        .float32_bits(capture.rect.position.y)
        .float32_bits(capture.rect.size.x)
        .float32_bits(capture.rect.size.y)
        .array_end();
    json.key("color")
        .array_begin()
        .float32(capture.color.r)
        .float32(capture.color.g)
        .float32(capture.color.b)
        .float32(capture.color.a)
        .array_end();
    json.key("color_bits")
        .array_begin()
        .float32_bits(capture.color.r)
        .float32_bits(capture.color.g)
        .float32_bits(capture.color.b)
        .float32_bits(capture.color.a)
        .array_end();
    json.field("antialiased", capture.antialiased);
    json.object_end();
  }
  json.array_end();

  json.key("canvas_item_add_polygon").array_begin();
  for (const PolygonCapture &capture : s.polygons) {
    json.object_begin();
    json.field("item", std::to_string(capture.item));
    json.key("points");
    write_vector2_array(&json, capture.points, false);
    json.key("point_bits");
    write_vector2_array(&json, capture.points, true);
    json.field("points_total", capture.points_total);
    json.key("colors");
    write_color_array(&json, capture.colors, false);
    json.key("color_bits");
    write_color_array(&json, capture.colors, true);
    json.field("colors_total", capture.colors_total);
    json.field("uvs_count", capture.uvs_count);
    json.field("texture", std::to_string(capture.texture));
    json.object_end();
  }
  json.array_end();

  json.key("texture_2d_create");
  write_image_captures(&json, s.creates, false);
  json.key("texture_2d_update");
  write_image_captures(&json, s.updates, true);
  if (!g_skipped[kSetCanvasGroupMode] && !g_omitted[kSetCanvasGroupMode]) {
    // CG1 (render-stream-10.md "Capture"): the out-of-range modes passed through unmirrored.
    json.field("canvas_group_mode_invalid",
               static_cast<int64_t>(g_canvas_group_mode_invalid.load()));
  }
#if SCENEWIRE_DEV_PATHS
  if (g_multimesh_hooked) {
    // PM1 (`mm-hook-census`): per multimesh hook (and free of a multimesh), the calls the mirror
    // saw while streaming, those it accepted (GLES3's checks) and those that moved the version.
    json.key("multimesh").object_begin();
    for (const HookSpec &spec : kSpecs) {
      if (!is_multimesh_hook(spec.id) && spec.id != kFree) {
        continue;
      }
      json.key(spec.name).object_begin();
      json.field("mirrored", static_cast<int64_t>(g_mm_seen[spec.id].load()));
      json.field("accepted", static_cast<int64_t>(g_mm_accepted[spec.id].load()));
      json.field("changed", static_cast<int64_t>(g_mm_changed[spec.id].load()));
      json.object_end();
    }
    json.object_end();
  }
#endif
#if SCENEWIRE_DEV_PATHS
  if (g_particles_hooked) {
    // PM5 (`pt-hook-census`): per particles hook (and free of an emitter), the calls the mirror
    // saw while streaming, those it accepted and those that moved the version.
    json.key("particles").object_begin();
    for (const HookSpec &spec : kSpecs) {
      if (!is_particles_hook(spec.id) && spec.id != kFree) {
        continue;
      }
      json.key(spec.name).object_begin();
      json.field("mirrored", static_cast<int64_t>(g_pt_seen[spec.id].load()));
      json.field("accepted", static_cast<int64_t>(g_pt_accepted[spec.id].load()));
      json.field("changed", static_cast<int64_t>(g_pt_changed[spec.id].load()));
      json.object_end();
    }
    json.object_end();
  }
#endif
  if (g_path_hook_records && !g_omitted[kTextureSetPath]) {
    // G8kc: every texture_set_path call (the paths of the hook log), in call order.
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    json.key("texture_set_path").array_begin();
    for (const auto &call : g_set_path_calls) {
      json.object_begin();
      json.field("texture", std::to_string(call.first));
      json.field("path", call.second);
      json.object_end();
    }
    json.array_end();
  }

  // Optional hooks: deduplicated entries, each with calls/first_frame/last_frame.
  // Arrays keep at most 64 elements (the *_total fields carry the real sizes).
  json.key("canvas_item_add_triangle_array").array_begin();
  for (const GeometryEntry &e : s.triangle_arrays.entries) {
    write_geometry(&json, e, GeometryKind::kTriangleArray);
  }
  json.array_end();
  json.key("canvas_item_add_primitive").array_begin();
  for (const GeometryEntry &e : s.primitives.entries) {
    write_geometry(&json, e, GeometryKind::kPrimitive);
  }
  json.array_end();
  json.key("canvas_item_add_polyline").array_begin();
  for (const GeometryEntry &e : s.polylines.entries) {
    write_geometry(&json, e, GeometryKind::kPolyline);
  }
  json.array_end();
  // Calibrator 7: draw_multiline / draw_dashed_line.
  json.key("canvas_item_add_multiline").array_begin();
  for (const GeometryEntry &e : s.multilines.entries) {
    write_geometry(&json, e, GeometryKind::kMultiline);
  }
  json.array_end();

  write_log(&json, "canvas_item_add_nine_patch", s.nine_patches,
            [](JsonWriter *j, const PodEntry<NinePatchKey> &e) {
              write_rid(j, "item", e.key.item);
              write_floats(j, "rect", e.key.rect);
              write_floats(j, "source", e.key.source);
              write_rid(j, "texture", e.key.texture);
              write_floats(j, "topleft", e.key.topleft);
              write_floats(j, "bottomright", e.key.bottomright);
              j->field("x_axis_mode", static_cast<int64_t>(e.key.x_axis_mode));
              j->field("y_axis_mode", static_cast<int64_t>(e.key.y_axis_mode));
              j->field("draw_center", e.key.draw_center);
              write_floats(j, "modulate", e.key.modulate);
            });
  write_log(&json, "canvas_item_add_line", s.lines, [](JsonWriter *j, const PodEntry<LineKey> &e) {
    write_rid(j, "item", e.key.item);
    write_floats(j, "from", e.key.from);
    write_floats(j, "to", e.key.to);
    write_floats(j, "color", e.key.color);
    write_floats(j, "width", &e.key.width, 1);
    j->field("antialiased", e.key.antialiased);
  });
  write_log(&json, "canvas_item_add_circle", s.circles,
            [](JsonWriter *j, const PodEntry<CircleKey> &e) {
              write_rid(j, "item", e.key.item);
              write_floats(j, "position", e.key.position);
              write_floats(j, "radius", &e.key.radius, 1);
              write_floats(j, "color", e.key.color);
              j->field("antialiased", e.key.antialiased);
            });
  const auto item_transform_writer = [](JsonWriter *j, const PodEntry<ItemTransformKey> &e) {
    write_rid(j, "item", e.key.item);
    write_floats(j, "transform", e.key.transform);
  };
  write_log(&json, "canvas_item_add_set_transform", s.add_set_transforms, item_transform_writer);
  write_log(&json, "canvas_item_set_transform", s.set_transforms, item_transform_writer);
  write_log(&json, "canvas_item_set_modulate", s.set_modulates,
            [](JsonWriter *j, const PodEntry<ItemColorKey> &e) {
              write_rid(j, "item", e.key.item);
              write_floats(j, "color", e.key.color);
            });
  write_log(&json, "canvas_item_add_mesh", s.add_meshes,
            [](JsonWriter *j, const PodEntry<AddMeshKey> &e) {
              write_rid(j, "item", e.key.item);
              write_rid(j, "mesh", e.key.mesh);
              write_floats(j, "transform", e.key.transform);
              write_floats(j, "modulate", e.key.modulate);
              write_rid(j, "texture", e.key.texture);
            });
  write_log(&json, "canvas_item_add_multimesh", s.add_multimeshes,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "item", e.key.a);
              write_rid(j, "mesh", e.key.b);
              write_rid(j, "texture", e.key.c);
            });
  write_log(&json, "canvas_item_create", s.canvas_item_creates,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "rid", e.key.a); });
  write_log(&json, "canvas_item_clear", s.canvas_item_clears,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "item", e.key.a); });
  write_log(&json, "canvas_item_set_material", s.set_materials,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "item", e.key.a);
              write_rid(j, "material", e.key.b);
            });
  write_log(&json, "mesh_create", s.mesh_creates,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "rid", e.key.a); });
  write_log(&json, "mesh_add_surface", s.mesh_surfaces,
            [](JsonWriter *j, const PodEntry<MeshSurfaceKey> &e) {
              write_rid(j, "mesh", e.key.mesh);
              j->field("primitive", static_cast<int64_t>(e.key.primitive));
              j->field("format", std::to_string(e.key.format));
              j->field("vertex_count", static_cast<int64_t>(e.key.vertex_count));
              j->field("vertex_data_size", e.key.vertex_data_size);
              j->field("attribute_data_size", e.key.attribute_data_size);
              j->field("skin_data_size", e.key.skin_data_size);
              j->field("index_count", static_cast<int64_t>(e.key.index_count));
              j->field("index_data_size", e.key.index_data_size);
              write_aabb(j, e.key.aabb);
            });
  write_log(&json, "mesh_surface_update_vertex_region", s.vertex_regions,
            [](JsonWriter *j, const PodEntry<RegionKey> &e) { write_region(j, e); });
  write_log(&json, "mesh_surface_update_attribute_region", s.attribute_regions,
            [](JsonWriter *j, const PodEntry<RegionKey> &e) { write_region(j, e); });
  write_log(&json, "mesh_clear", s.mesh_clears,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "mesh", e.key.a); });
  write_log(&json, "mesh_set_custom_aabb", s.mesh_aabbs,
            [](JsonWriter *j, const PodEntry<MeshAabbKey> &e) {
              write_rid(j, "mesh", e.key.mesh);
              write_aabb(j, e.key.aabb);
            });
  write_log(&json, "shader_create_from_code", s.shader_creates,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "rid", e.key.a); });
  write_log(&json, "shader_set_code", s.shader_codes,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "shader", e.key.a); });
  write_log(&json, "material_set_param", s.material_params,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "material", e.key.a);
            });
  // Freed RIDs, deduplicated like the optional hooks (a RID is freed once, so
  // in practice this is the first 32 frees and a dropped count).
  write_log(&json, "free", s.frees,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "rid", e.key.a); });
  // Calibrator 3.
  write_log(&json, "viewport_attach_canvas", s.viewport_attaches,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "viewport", e.key.a);
              write_rid(j, "canvas", e.key.b);
            });
  write_log(&json, "viewport_set_canvas_transform", s.viewport_canvas_transforms,
            [](JsonWriter *j, const PodEntry<ViewportCanvasTransformKey> &e) {
              write_rid(j, "viewport", e.key.viewport);
              write_rid(j, "canvas", e.key.canvas);
              write_floats(j, "transform", e.key.transform);
            });
  write_log(&json, "canvas_create", s.canvas_creates,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "rid", e.key.a); });
  write_log(&json, "canvas_item_set_parent", s.set_parents,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "item", e.key.a);
              write_rid(j, "parent", e.key.b);
            });
  const auto item_bool_writer = [](const char *name) {
    return [name](JsonWriter *j, const PodEntry<ItemValueKey> &e) {
      write_rid(j, "item", e.key.item);
      j->field(name, e.key.value != 0);
    };
  };
  const auto item_int_writer = [](const char *name) {
    return [name](JsonWriter *j, const PodEntry<ItemValueKey> &e) {
      write_rid(j, "item", e.key.item);
      j->field(name, e.key.value);
    };
  };
  write_log(&json, "canvas_item_set_visible", s.set_visibles, item_bool_writer("visible"));
  write_log(&json, "canvas_item_set_clip", s.set_clips, item_bool_writer("clip"));
  write_log(&json, "canvas_item_set_custom_rect", s.set_custom_rects,
            [](JsonWriter *j, const PodEntry<ItemCustomRectKey> &e) {
              write_rid(j, "item", e.key.item);
              j->field("custom_rect", e.key.enabled);
              write_floats(j, "rect", e.key.rect);
            });
  write_log(&json, "canvas_item_set_self_modulate", s.set_self_modulates,
            [](JsonWriter *j, const PodEntry<ItemColorKey> &e) {
              write_rid(j, "item", e.key.item);
              write_floats(j, "color", e.key.color);
            });
  write_log(&json, "canvas_item_set_visibility_layer", s.set_visibility_layers,
            item_int_writer("visibility_layer"));
  write_log(&json, "canvas_item_set_z_index", s.set_z_indices, item_int_writer("z_index"));
  write_log(&json, "canvas_item_set_draw_index", s.set_draw_indices,
            item_int_writer("draw_index"));
  write_log(&json, "canvas_item_set_z_as_relative_to_parent", s.set_z_as_relatives,
            item_bool_writer("z_relative"));
  write_log(&json, "canvas_item_set_draw_behind_parent", s.set_draw_behinds,
            item_bool_writer("behind"));
  // Calibrator 5. The two texture-rect draws carry their
  // full arguments (negative sizes, that is flips, as the engine received them);
  // so does the msdf draw.
  write_log(&json, "canvas_item_add_texture_rect", s.texture_rects,
            [](JsonWriter *j, const PodEntry<TextureRectKey> &e) {
              write_rid(j, "item", e.key.item);
              write_floats(j, "rect", e.key.rect);
              write_rid(j, "texture", e.key.texture);
              j->field("tile", e.key.tile);
              write_floats(j, "modulate", e.key.modulate);
              j->field("transpose", e.key.transpose);
            });
  write_log(&json, "canvas_item_add_texture_rect_region", s.texture_rect_regions,
            [](JsonWriter *j, const PodEntry<TextureRectRegionKey> &e) {
              write_rid(j, "item", e.key.item);
              write_floats(j, "rect", e.key.rect);
              write_rid(j, "texture", e.key.texture);
              write_floats(j, "source", e.key.source);
              write_floats(j, "modulate", e.key.modulate);
              j->field("transpose", e.key.transpose);
              j->field("clip_uv", e.key.clip_uv);
            });
  write_log(&json, "canvas_item_add_msdf_texture_rect_region", s.msdf_rects,
            [](JsonWriter *j, const PodEntry<MsdfRectKey> &e) {
              write_rid(j, "item", e.key.item);
              write_floats(j, "rect", e.key.rect);
              write_rid(j, "texture", e.key.texture);
              write_floats(j, "source", e.key.source);
              write_floats(j, "modulate", e.key.modulate);
              j->field("outline_size", static_cast<int64_t>(e.key.outline_size));
              write_floats(j, "px_range", &e.key.px_range, 1);
              write_floats(j, "scale", &e.key.scale, 1);
            });
  write_log(&json, "texture_2d_placeholder_create", s.placeholder_creates,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "rid", e.key.a); });
  write_log(&json, "texture_replace", s.texture_replaces,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "texture", e.key.a);
              write_rid(j, "by_texture", e.key.b);
            });
  const auto rid_int_writer = [](const char *rid_name, const char *name) {
    return [rid_name, name](JsonWriter *j, const PodEntry<ItemValueKey> &e) {
      write_rid(j, rid_name, e.key.item);
      j->field(name, e.key.value);
    };
  };
  write_log(&json, "viewport_set_default_canvas_item_texture_filter", s.viewport_texture_filters,
            rid_int_writer("viewport", "filter"));
  write_log(&json, "viewport_set_default_canvas_item_texture_repeat", s.viewport_texture_repeats,
            rid_int_writer("viewport", "repeat"));
  write_log(&json, "canvas_texture_create", s.canvas_texture_creates,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "rid", e.key.a); });
  write_log(&json, "canvas_texture_set_channel", s.canvas_texture_channels,
            [](JsonWriter *j, const PodEntry<ChannelKey> &e) {
              write_rid(j, "canvas_texture", e.key.canvas_texture);
              j->field("channel", e.key.channel);
              write_rid(j, "texture", e.key.texture);
            });
  write_log(&json, "canvas_texture_set_texture_filter", s.canvas_texture_filters,
            rid_int_writer("canvas_texture", "filter"));
  write_log(&json, "canvas_texture_set_texture_repeat", s.canvas_texture_repeats,
            rid_int_writer("canvas_texture", "repeat"));
  write_log(&json, "canvas_item_set_default_texture_filter", s.item_texture_filters,
            rid_int_writer("item", "filter"));
  write_log(&json, "canvas_item_set_default_texture_repeat", s.item_texture_repeats,
            rid_int_writer("item", "repeat"));
  write_log(&json, "canvas_item_add_lcd_texture_rect_region", s.lcd_rects,
            [](JsonWriter *j, const PodEntry<LcdRectKey> &e) {
              write_rid(j, "item", e.key.item);
              write_floats(j, "rect", e.key.rect);
              write_rid(j, "texture", e.key.texture);
              write_floats(j, "source", e.key.source);
              write_floats(j, "modulate", e.key.modulate);
            });
  // Calibrator 6: the bool crosses only into counters.json's captured; the
  // mirror tap (add_unsupported) ignores it.
  write_log(&json, "canvas_item_add_clip_ignore", s.clip_ignores, item_bool_writer("ignore"));
  // Calibrator 7.
  write_log(&json, "mesh_create_from_surfaces", s.mesh_create_from_surfaces_calls,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "rid", e.key.a);
              j->field("surface_count", static_cast<int64_t>(e.key.b));
            });
  write_log(&json, "mesh_surface_update_skin_region", s.skin_regions,
            [](JsonWriter *j, const PodEntry<RegionKey> &e) { write_region(j, e); });
  write_log(&json, "mesh_surface_update_index_region", s.index_regions,
            [](JsonWriter *j, const PodEntry<RegionKey> &e) { write_region(j, e); });
  write_log(&json, "mesh_surface_remove", s.mesh_surface_removes, item_int_writer("surface"));
  write_log(&json, "canvas_item_add_particles", s.add_particles,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "item", e.key.a);
              write_rid(j, "particles", e.key.b);
              write_rid(j, "texture", e.key.c);
            });
  write_log(&json, "canvas_item_add_animation_slice", s.animation_slices,
            [](JsonWriter *j, const PodEntry<AnimationSliceKey> &e) {
              write_rid(j, "item", e.key.item);
              write_floats(j, "animation_length", &e.key.animation_length, 1);
              write_floats(j, "slice_begin", &e.key.slice_begin, 1);
              write_floats(j, "slice_end", &e.key.slice_end, 1);
              write_floats(j, "offset", &e.key.offset, 1);
            });
  write_log(&json, "canvas_item_attach_skeleton", s.attach_skeletons,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "item", e.key.a);
              write_rid(j, "skeleton", e.key.b);
            });
  // Calibrator 8. The decoded name/value never appear here; only
  // RIDs and plain scalars, as material_set_param/shader_set_code already keep to RID only.
  write_log(&json, "shader_create", s.shader_create_calls,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "rid", e.key.a); });
  write_log(&json, "shader_set_default_texture_parameter", s.shader_default_textures,
            [](JsonWriter *j, const PodEntry<ShaderDefaultTextureKey> &e) {
              write_rid(j, "shader", e.key.shader);
              write_rid(j, "texture", e.key.texture);
              j->field("index", static_cast<int64_t>(e.key.index));
            });
  write_log(&json, "material_create", s.material_create_calls,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "rid", e.key.a); });
  write_log(&json, "material_create_from_shader", s.material_create_from_shader_calls,
            [](JsonWriter *j, const PodEntry<MaterialShaderKey> &e) {
              write_rid(j, "material", e.key.material);
              write_rid(j, "shader", e.key.shader);
            });
  write_log(&json, "material_set_shader", s.material_set_shaders,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "material", e.key.a);
              write_rid(j, "shader", e.key.b);
            });
  write_log(&json, "canvas_set_modulate", s.canvas_set_modulates,
            [](JsonWriter *j, const PodEntry<ItemColorKey> &e) {
              write_rid(j, "canvas", e.key.item);
              write_floats(j, "color", e.key.color);
            });
  write_log(&json, "canvas_item_set_use_parent_material", s.set_use_parent_materials,
            item_bool_writer("enable"));
  write_log(&json, "canvas_item_set_instance_shader_parameter", s.set_instance_shader_parameters,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) { write_rid(j, "item", e.key.a); });
  write_log(&json, "canvas_light_attach_to_canvas", s.canvas_light_attaches,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "light", e.key.a);
              write_rid(j, "canvas", e.key.b);
            });
  // Calibrator 9: decode only, no classification (the mirror classifies).
  write_log(&json, "viewport_remove_canvas", s.viewport_remove_canvases,
            [](JsonWriter *j, const PodEntry<RidTripleKey> &e) {
              write_rid(j, "viewport", e.key.a);
              write_rid(j, "canvas", e.key.b);
            });
  write_log(&json, "viewport_set_global_canvas_transform", s.viewport_global_canvas_transforms,
            [](JsonWriter *j, const PodEntry<ViewportTransformKey> &e) {
              write_rid(j, "viewport", e.key.viewport);
              write_floats(j, "transform", e.key.transform);
            });
  write_log(&json, "viewport_set_canvas_stacking", s.canvas_stackings,
            [](JsonWriter *j, const PodEntry<CanvasStackingKey> &e) {
              write_rid(j, "viewport", e.key.viewport);
              write_rid(j, "canvas", e.key.canvas);
              j->field("layer", static_cast<int64_t>(e.key.layer));
              j->field("sublayer", static_cast<int64_t>(e.key.sublayer));
            });
  write_log(&json, "canvas_set_item_mirroring", s.canvas_item_mirrorings,
            [](JsonWriter *j, const PodEntry<CanvasItemMirroringKey> &e) {
              write_rid(j, "canvas", e.key.canvas);
              write_rid(j, "item", e.key.item);
              write_floats(j, "mirroring", e.key.mirroring);
            });
  write_log(&json, "canvas_set_item_repeat", s.canvas_item_repeats,
            [](JsonWriter *j, const PodEntry<CanvasItemRepeatKey> &e) {
              write_rid(j, "item", e.key.item);
              write_floats(j, "repeat_size", e.key.repeat_size);
              j->field("repeat_times", static_cast<int64_t>(e.key.repeat_times));
            });
  write_log(&json, "canvas_set_parent", s.canvas_set_parents,
            [](JsonWriter *j, const PodEntry<CanvasParentKey> &e) {
              write_rid(j, "canvas", e.key.canvas);
              write_rid(j, "parent", e.key.parent);
              write_floats(j, "scale", &e.key.scale, 1);
            });
  json.object_end();

  // Distinct calls that arrived after an optional hook's log was full.
  json.key("captured_dropped").object_begin();
  json.field("canvas_item_add_triangle_array", static_cast<int64_t>(s.triangle_arrays.dropped));
  json.field("canvas_item_add_primitive", static_cast<int64_t>(s.primitives.dropped));
  json.field("canvas_item_add_polyline", static_cast<int64_t>(s.polylines.dropped));
  json.field("canvas_item_add_nine_patch", static_cast<int64_t>(s.nine_patches.dropped));
  json.field("canvas_item_add_line", static_cast<int64_t>(s.lines.dropped));
  json.field("canvas_item_add_circle", static_cast<int64_t>(s.circles.dropped));
  json.field("canvas_item_add_set_transform", static_cast<int64_t>(s.add_set_transforms.dropped));
  json.field("canvas_item_set_transform", static_cast<int64_t>(s.set_transforms.dropped));
  json.field("canvas_item_set_modulate", static_cast<int64_t>(s.set_modulates.dropped));
  json.field("canvas_item_add_mesh", static_cast<int64_t>(s.add_meshes.dropped));
  json.field("canvas_item_add_multimesh", static_cast<int64_t>(s.add_multimeshes.dropped));
  json.field("canvas_item_create", static_cast<int64_t>(s.canvas_item_creates.dropped));
  json.field("canvas_item_clear", static_cast<int64_t>(s.canvas_item_clears.dropped));
  json.field("canvas_item_set_material", static_cast<int64_t>(s.set_materials.dropped));
  json.field("mesh_create", static_cast<int64_t>(s.mesh_creates.dropped));
  json.field("mesh_add_surface", static_cast<int64_t>(s.mesh_surfaces.dropped));
  json.field("mesh_surface_update_vertex_region",
             static_cast<int64_t>(s.vertex_regions.dropped));
  json.field("mesh_surface_update_attribute_region",
             static_cast<int64_t>(s.attribute_regions.dropped));
  json.field("mesh_clear", static_cast<int64_t>(s.mesh_clears.dropped));
  json.field("mesh_set_custom_aabb", static_cast<int64_t>(s.mesh_aabbs.dropped));
  json.field("shader_create_from_code", static_cast<int64_t>(s.shader_creates.dropped));
  json.field("shader_set_code", static_cast<int64_t>(s.shader_codes.dropped));
  json.field("material_set_param", static_cast<int64_t>(s.material_params.dropped));
  json.field("free", static_cast<int64_t>(s.frees.dropped));
  json.field("viewport_attach_canvas", static_cast<int64_t>(s.viewport_attaches.dropped));
  json.field("viewport_set_canvas_transform",
             static_cast<int64_t>(s.viewport_canvas_transforms.dropped));
  json.field("canvas_create", static_cast<int64_t>(s.canvas_creates.dropped));
  json.field("canvas_item_set_parent", static_cast<int64_t>(s.set_parents.dropped));
  json.field("canvas_item_set_visible", static_cast<int64_t>(s.set_visibles.dropped));
  json.field("canvas_item_set_clip", static_cast<int64_t>(s.set_clips.dropped));
  json.field("canvas_item_set_custom_rect", static_cast<int64_t>(s.set_custom_rects.dropped));
  json.field("canvas_item_set_self_modulate", static_cast<int64_t>(s.set_self_modulates.dropped));
  json.field("canvas_item_set_visibility_layer",
             static_cast<int64_t>(s.set_visibility_layers.dropped));
  json.field("canvas_item_set_z_index", static_cast<int64_t>(s.set_z_indices.dropped));
  json.field("canvas_item_set_draw_index", static_cast<int64_t>(s.set_draw_indices.dropped));
  json.field("canvas_item_set_z_as_relative_to_parent",
             static_cast<int64_t>(s.set_z_as_relatives.dropped));
  json.field("canvas_item_set_draw_behind_parent",
             static_cast<int64_t>(s.set_draw_behinds.dropped));
  json.field("canvas_item_add_texture_rect", static_cast<int64_t>(s.texture_rects.dropped));
  json.field("canvas_item_add_texture_rect_region",
             static_cast<int64_t>(s.texture_rect_regions.dropped));
  json.field("canvas_item_add_msdf_texture_rect_region",
             static_cast<int64_t>(s.msdf_rects.dropped));
  json.field("texture_2d_placeholder_create",
             static_cast<int64_t>(s.placeholder_creates.dropped));
  json.field("texture_replace", static_cast<int64_t>(s.texture_replaces.dropped));
  json.field("viewport_set_default_canvas_item_texture_filter",
             static_cast<int64_t>(s.viewport_texture_filters.dropped));
  json.field("viewport_set_default_canvas_item_texture_repeat",
             static_cast<int64_t>(s.viewport_texture_repeats.dropped));
  json.field("canvas_texture_create", static_cast<int64_t>(s.canvas_texture_creates.dropped));
  json.field("canvas_texture_set_channel",
             static_cast<int64_t>(s.canvas_texture_channels.dropped));
  json.field("canvas_texture_set_texture_filter",
             static_cast<int64_t>(s.canvas_texture_filters.dropped));
  json.field("canvas_texture_set_texture_repeat",
             static_cast<int64_t>(s.canvas_texture_repeats.dropped));
  json.field("canvas_item_set_default_texture_filter",
             static_cast<int64_t>(s.item_texture_filters.dropped));
  json.field("canvas_item_set_default_texture_repeat",
             static_cast<int64_t>(s.item_texture_repeats.dropped));
  json.field("canvas_item_add_lcd_texture_rect_region",
             static_cast<int64_t>(s.lcd_rects.dropped));
  json.field("canvas_item_add_clip_ignore", static_cast<int64_t>(s.clip_ignores.dropped));
  json.field("mesh_create_from_surfaces",
             static_cast<int64_t>(s.mesh_create_from_surfaces_calls.dropped));
  json.field("mesh_surface_update_skin_region", static_cast<int64_t>(s.skin_regions.dropped));
  json.field("mesh_surface_update_index_region", static_cast<int64_t>(s.index_regions.dropped));
  json.field("mesh_surface_remove", static_cast<int64_t>(s.mesh_surface_removes.dropped));
  json.field("canvas_item_add_multiline", static_cast<int64_t>(s.multilines.dropped));
  json.field("canvas_item_add_particles", static_cast<int64_t>(s.add_particles.dropped));
  json.field("canvas_item_add_animation_slice", static_cast<int64_t>(s.animation_slices.dropped));
  json.field("canvas_item_attach_skeleton", static_cast<int64_t>(s.attach_skeletons.dropped));
  json.field("shader_create", static_cast<int64_t>(s.shader_create_calls.dropped));
  json.field("shader_set_default_texture_parameter",
             static_cast<int64_t>(s.shader_default_textures.dropped));
  json.field("material_create", static_cast<int64_t>(s.material_create_calls.dropped));
  json.field("material_create_from_shader",
             static_cast<int64_t>(s.material_create_from_shader_calls.dropped));
  json.field("material_set_shader", static_cast<int64_t>(s.material_set_shaders.dropped));
  json.field("canvas_set_modulate", static_cast<int64_t>(s.canvas_set_modulates.dropped));
  json.field("canvas_item_set_use_parent_material",
             static_cast<int64_t>(s.set_use_parent_materials.dropped));
  json.field("canvas_item_set_instance_shader_parameter",
             static_cast<int64_t>(s.set_instance_shader_parameters.dropped));
  json.field("canvas_light_attach_to_canvas",
             static_cast<int64_t>(s.canvas_light_attaches.dropped));
  json.field("viewport_remove_canvas",
             static_cast<int64_t>(s.viewport_remove_canvases.dropped));
  json.field("viewport_set_global_canvas_transform",
             static_cast<int64_t>(s.viewport_global_canvas_transforms.dropped));
  json.field("viewport_set_canvas_stacking", static_cast<int64_t>(s.canvas_stackings.dropped));
  json.field("canvas_set_item_mirroring",
             static_cast<int64_t>(s.canvas_item_mirrorings.dropped));
  json.field("canvas_set_item_repeat", static_cast<int64_t>(s.canvas_item_repeats.dropped));
  json.field("canvas_set_parent", static_cast<int64_t>(s.canvas_set_parents.dropped));
  json.object_end();

  // G2a: the payload-copy capability and the texture hook log's counters.
  json.field("image_payload_available", g_image_binds.payload_available);
  json.field("texture_update_unknown",
             static_cast<int64_t>(rs::resource_log().update_unknown()));
  // HC1: hook-log lines formatted since arm (0 while no resources.jsonl file is open).
  json.field("hook_log_lines_formatted",
             static_cast<int64_t>(rs::resource_log().lines_formatted()));
  // mesh surface SHA-256s since arm -- the mirror's (all, and those
  // over dynamic meshes' surfaces), and the hook's re-hashes of region updates for its log -- and
  // the mirror's copy-on-write payload copies.
  {
    const rs::MirrorStats ms = rs::mirror_stats();
    json.key("mesh_hashes").object_begin();
    json.field("mirror_surfaces", static_cast<int64_t>(ms.mesh_surface_hashes));
    json.field("mirror_dynamic_surfaces", static_cast<int64_t>(ms.dynamic_surface_hashes));
    json.field("hook_region_rehashes",
               static_cast<int64_t>(g_mesh_region_rehashes.load(std::memory_order_relaxed)));
    json.field("mirror_payload_copies", static_cast<int64_t>(ms.mesh_payload_copies));
    json.object_end();
  }
  // the persistent item table's account, and the shadow oracle's
  // (GRC_HC_SHADOW=1: `checked` snapshots compared with the full walk, `mismatches` of them).
  {
    const rs::MirrorStats ms = rs::mirror_stats();
    json.key("hc_tables").object_begin();
    json.field("items_visited", static_cast<int64_t>(ms.hc_items_visited));
    json.field("items_republished", static_cast<int64_t>(ms.hc_items_republished));
    json.field("full_rebuilds", static_cast<int64_t>(ms.hc_full_rebuilds));
    json.field("derived_all", static_cast<int64_t>(ms.hc_derived_all));
    json.field("dirty_marks_dropped", static_cast<int64_t>(ms.hc_dirty_marks_dropped));
    json.field("resources_visited", static_cast<int64_t>(ms.hc_resources_visited));
    json.field("resources_republished", static_cast<int64_t>(ms.hc_resources_republished));
    json.field("texture_marks_dropped",
               static_cast<int64_t>(ms.hc_dirty_marks_dropped_textures));
    json.object_end();
    json.key("hc_shadow").object_begin();
    json.field("enabled", rs::mirror_instance().hc_shadow_enabled());
    json.field("checked", static_cast<int64_t>(ms.hc_shadow_checked));
    json.field("mismatches", static_cast<int64_t>(ms.hc_shadow_mismatches));
    json.field("first", rs::mirror_instance().hc_shadow_failure());
    // A sabotage leg's mismatches are its point (run-hc1.sh judges them; hc-shadow-scan.py skips it).
    json.field("sabotage", rs::mirror_instance().hc_sabotage());
    json.object_end();
  }

  json.object_end();
  return json.take();
}

}  // namespace grc
