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

#include "hooks_internal.h"

namespace grc {

namespace {
#if SCENEWIRE_DEV_PATHS
bool is_multimesh_hook(size_t id) { return id >= kFirstMultimeshHook && id <= kLastMultimeshHook; }
bool is_particles_hook(size_t id) { return id >= kFirstParticlesHook && id <= kLastParticlesHook; }
#endif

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


std::string hooks_counters_json(uint64_t frames_total, uint64_t frames_armed) {
  JsonWriter json;
  json.object_begin();
  json.field("schema", std::string("render-stream-gate-minus1-counters/1"));
  json.field("frames_total", static_cast<int64_t>(frames_total));
  json.field("frames_armed", static_cast<int64_t>(frames_armed));
  json.field("image_details_available", g_image_binds.available);
  if (g_iface.image_get_data) json.field("image_data_copies", image_data_copies());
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
    // CG1: the out-of-range modes passed through unmirrored.
    json.field("canvas_group_mode_invalid",
               static_cast<int64_t>(g_canvas_group_mode_invalid.load()));
  }
  // Only where the engine has the argument, so other engines' counters are unchanged.
  if (engine_profile().viewport_size_has_view_count) {
    json.field("viewport_view_count_other",
               static_cast<int64_t>(g_viewport_view_count_other.load()));
  }
  if (engine_profile().particle_process_time_has_residual) {
    json.field("particle_residual_nonzero",
               static_cast<int64_t>(g_particle_residual_nonzero.load()));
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
