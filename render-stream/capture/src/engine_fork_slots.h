// The slot of every call the capture makes in the forked 4.7.2 build engine_profile.h names by
// its build ID. verify-fork-calibration.sh proves each from the engine file, and
// self-test-fork-calibration.py compares this list with the table it verified.

#pragma once

#include <cstdint>
#include <string_view>

namespace grc {

struct EngineSlot {
  std::string_view name;
  std::int64_t slot;
};

inline constexpr EngineSlot kForkSlots[] = {
  {"texture_2d_create", 23}, {"texture_proxy_create", 27}, {"texture_2d_update", 30},
  {"texture_proxy_update", 33}, {"texture_2d_placeholder_create", 35}, {"texture_replace", 41},
  {"texture_set_size_override", 42}, {"texture_set_path", 43}, {"shader_create", 56},
  {"shader_create_from_code", 57}, {"shader_set_code", 58},
  {"shader_set_default_texture_parameter", 63}, {"material_create", 66},
  {"material_create_from_shader", 67}, {"material_set_shader", 68}, {"material_set_param", 69},
  {"material_set_render_priority", 71}, {"material_set_next_pass", 72},
  {"mesh_create_from_surfaces", 74}, {"mesh_create", 75}, {"mesh_add_surface", 86},
  {"mesh_surface_update_vertex_region", 90}, {"mesh_surface_update_attribute_region", 91},
  {"mesh_surface_update_skin_region", 92}, {"mesh_surface_update_index_region", 93},
  {"mesh_set_custom_aabb", 98}, {"mesh_surface_remove", 103}, {"mesh_clear", 104},
  {"multimesh_create", 106}, {"multimesh_allocate_data", 107}, {"multimesh_set_mesh", 109},
  {"multimesh_instance_set_transform", 110}, {"multimesh_instance_set_transform_2d", 111},
  {"multimesh_instance_set_color", 112}, {"multimesh_instance_set_custom_data", 113},
  {"multimesh_set_custom_aabb", 116}, {"multimesh_set_buffer", 122},
  {"multimesh_set_buffer_interpolated", 126}, {"multimesh_set_physics_interpolated", 127},
  {"multimesh_set_visible_instances", 131},
  {"skeleton_create", 133},
  {"skeleton_allocate_data", 134},
  {"skeleton_bone_set_transform_2d", 138},
  {"skeleton_set_base_transform_2d", 140},
  {"skeleton_set_bone_transforms_2d", 141},
  {"particles_create", 233}, {"particles_set_mode", 234},
  {"particles_set_emitting", 235}, {"particles_set_amount", 237},
  {"particles_set_amount_ratio", 238}, {"particles_set_lifetime", 239},
  {"particles_set_one_shot", 240}, {"particles_set_pre_process_time", 241},
  {"particles_request_process_time", 242}, {"particles_set_explosiveness_ratio", 243},
  {"particles_set_randomness_ratio", 244}, {"particles_set_custom_aabb", 245},
  {"particles_set_speed_scale", 246}, {"particles_set_use_local_coordinates", 247},
  {"particles_set_process_material", 248}, {"particles_set_fixed_fps", 249},
  {"particles_set_interpolate", 250}, {"particles_set_fractional_delta", 251},
  {"particles_set_collision_base_size", 252}, {"particles_set_seed", 253},
  {"particles_set_transform_align", 254}, {"particles_set_trails", 257},
  {"particles_set_trail_bind_poses", 258}, {"particles_request_process", 260},
  {"particles_restart", 261}, {"particles_set_subemitter", 262}, {"particles_emit", 263},
  {"particles_set_draw_order", 264}, {"particles_set_draw_passes", 265},
  {"particles_set_draw_pass_mesh", 266}, {"particles_set_emission_transform", 268},
  {"particles_set_emitter_velocity", 269}, {"particles_set_interp_to_end", 270},
  {"viewport_create", 302}, {"viewport_set_size", 304}, {"viewport_set_active", 305},
  {"viewport_set_parent_viewport", 306}, {"viewport_set_canvas_cull_mask", 307},
  {"viewport_set_update_mode", 315}, {"viewport_set_clear_mode", 317},
  {"viewport_get_texture", 319}, {"viewport_set_disable_3d", 321}, {"viewport_set_disable_2d", 322},
  {"viewport_attach_camera", 323}, {"viewport_set_scenario", 324}, {"viewport_attach_canvas", 325},
  {"viewport_remove_canvas", 326}, {"viewport_set_canvas_transform", 327},
  {"viewport_set_transparent_background", 329}, {"viewport_set_use_hdr_2d", 330},
  {"viewport_set_snap_2d_transforms_to_pixel", 332},
  {"viewport_set_snap_2d_vertices_to_pixel", 333},
  {"viewport_set_default_canvas_item_texture_filter", 334},
  {"viewport_set_default_canvas_item_texture_repeat", 335},
  {"viewport_set_global_canvas_transform", 336}, {"viewport_set_canvas_stacking", 337},
  {"viewport_set_msaa_2d", 342}, {"instance_set_scenario", 420}, {"canvas_create", 451},
  {"canvas_set_item_mirroring", 452}, {"canvas_set_item_repeat", 453}, {"canvas_set_modulate", 454},
  {"canvas_set_parent", 455}, {"canvas_texture_create", 457}, {"canvas_texture_set_channel", 458},
  {"canvas_texture_set_shading_parameters", 459}, {"canvas_texture_set_texture_filter", 460},
  {"canvas_texture_set_texture_repeat", 461}, {"canvas_item_create", 462},
  {"canvas_item_set_parent", 463}, {"canvas_item_set_default_texture_filter", 464},
  {"canvas_item_set_default_texture_repeat", 465}, {"canvas_item_set_visible", 466},
  {"canvas_item_set_transform", 469}, {"canvas_item_set_clip", 470},
  {"canvas_item_set_custom_rect", 472}, {"canvas_item_set_modulate", 473},
  {"canvas_item_set_self_modulate", 474}, {"canvas_item_set_visibility_layer", 475},
  {"canvas_item_set_draw_behind_parent", 476}, {"canvas_item_set_use_identity_transform", 477},
  {"canvas_item_add_line", 478}, {"canvas_item_add_polyline", 479},
  {"canvas_item_add_multiline", 480}, {"canvas_item_add_rect", 481},
  {"canvas_item_add_circle", 483}, {"canvas_item_add_texture_rect", 484},
  {"canvas_item_add_texture_rect_region", 485}, {"canvas_item_add_msdf_texture_rect_region", 486},
  {"canvas_item_add_lcd_texture_rect_region", 487}, {"canvas_item_add_nine_patch", 488},
  {"canvas_item_add_primitive", 489}, {"canvas_item_add_polygon", 490},
  {"canvas_item_add_triangle_array", 491}, {"canvas_item_add_mesh", 492},
  {"canvas_item_add_multimesh", 493}, {"canvas_item_add_particles", 494},
  {"canvas_item_add_set_transform", 495}, {"canvas_item_add_clip_ignore", 496},
  {"canvas_item_add_animation_slice", 497}, {"canvas_item_set_z_index", 499},
  {"canvas_item_set_z_as_relative_to_parent", 500}, {"canvas_item_set_copy_to_backbuffer", 501},
  {"canvas_item_attach_skeleton", 502}, {"canvas_item_clear", 503},
  {"canvas_item_set_draw_index", 504}, {"canvas_item_set_material", 505},
  {"canvas_item_set_use_parent_material", 506}, {"canvas_item_set_instance_shader_parameter", 507},
  {"canvas_item_set_canvas_group_mode", 512}, {"canvas_light_attach_to_canvas", 520},
  {"global_shader_parameter_add", 557}, {"global_shader_parameter_remove", 558},
  {"global_shader_parameter_set", 560}, {"global_shader_parameter_set_override", 561},
  {"free", 566},
  {"draw", 569}, {"get_default_clear_color", 594},
};

}  // namespace grc
