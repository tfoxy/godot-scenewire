//! Metadata key lists and accepted field values.

use super::*;

// ------------------------------------------------------------------------------------- key lists

pub(super) const SESSION_KEYS: &[&str] = &[
    "type",
    "protocol",
    "session_id",
    "stream",
    "engine",
    "capture",
    "viewport",
    "resources",
    "materials",
    "features",
    "publication",
    "sabotage",
    "blocks",
];
pub(super) const STREAM_KEYS: &[&str] = &["stream_id", "connection", "transport", "encoding"];
pub(super) const ENGINE_KEYS: &[&str] = &[
    "version_string",
    "sha256",
    "display_server",
    "rendering_driver",
    "rendering_method",
];
pub(super) const CAPTURE_KEYS: &[&str] = &["calibrator_version", "hooks_planned", "hooks_omitted"];
pub(super) const VIEWPORT_KEYS: &[&str] = &[
    "canvas_cull_mask",
    "root_canvas",
    "logical_size",
    "stretch",
    "stretch_applied_by",
    "root_size_policy",
    "presentation_size",
    "host_size_status",
    "host_window_size",
    "font_oversampling",
    "snap_2d",
];
pub(super) const STRETCH_KEYS: &[&str] = &["mode", "aspect", "scale_mode"];
pub(super) const SNAP_2D_KEYS: &[&str] = &["transforms", "vertices"];
/// `credit_window` right after `target_fps`.
pub(super) const PUBLICATION_KEYS: &[&str] = &["mode", "target_fps", "credit_window"];
// render-stream.md "Session record": "mesh_dynamic" after "texture_delivery" (last).
pub(super) const RESOURCES_KEYS: &[&str] = &[
    "hash",
    "payloads",
    "delivery",
    "inline_max_bytes",
    "max_payload_bytes",
    "permitted_formats",
    "fetch",
    "http_path",
    "auth",
    "decode",
    "texture_delivery",
    "mesh_dynamic",
];
pub(super) const MESH_DYNAMIC_KEYS: &[&str] = &["mode", "frames", "max_bytes"];
pub const MESH_DYNAMIC_MODES: &[&str] = &["auto", "off", "all"];
pub(super) const TEXTURE_DECODES: &[&str] = &["off", "engine"];
pub(super) const TEXTURE_DELIVERY_KEYS: &[&str] = &["mode", "encoder"];
/// The session's delivery modes, and the
/// variant encodings each offers beside `decoded`.
pub const DELIVERY_MODES: &[&str] = &["rgba", "passthrough", "basis-uastc", "basis-etc1s", "astc"];
pub fn mode_offers(mode: &str, encoding: VariantEncoding) -> bool {
    match mode {
        "passthrough" => encoding == VariantEncoding::Block,
        "basis-uastc" => matches!(encoding, VariantEncoding::Block | VariantEncoding::Uastc),
        "astc" => matches!(encoding, VariantEncoding::Block | VariantEncoding::Astc | VariantEncoding::Astc4096),
        "basis-etc1s" => encoding == VariantEncoding::Etc1s,
        _ => false,
    }
}
pub(super) const VARIANT_KEYS_OPACITY: &[&str] = &[
    "encoding",
    "hash",
    "payload_bytes",
    "format",
    "params",
    "opacity",
];
pub(super) const VARIANT_KEYS: &[&str] = &["encoding", "hash", "payload_bytes", "format", "params"];
pub(super) const ADOPTION_KEYS: &[&str] = &["mode", "frame"];
pub(super) const FEATURES_KEYS: &[&str] = &[
    "ops",
    "item_state",
    "canvas_state",
    "resources",
    "unsupported_resources",
    "observed_unsupported_ops",
    "unobserved",
    "publication",
];
pub(super) const MATERIALS_KEYS: &[&str] = &["shader_policy"];
pub(super) const SABOTAGE_KEYS: &[&str] = &["kind", "frame", "op"];
pub const SABOTAGE_KINDS: &[&str] = &[
    "freeze-frame",
    "omit-update",
    "perturb-transform",
    "omit-op",
    "patch-drop-item",
    "drop-message",
    "ignore-credit",
    "stale-coalesce",
    "stale-texture",
    "wrong-hash",
    "spurious-texture-update",
    "drop-resource",
    "unpin",
    "perturb-glyph",
    "perturb-vertex",
    "perturb-shader",
    "retain-superseded",
    // New at /8: legal in a /8 session only.
    "adopt-skip-state",
    "adopt-no-redraw",
    "adopt-skip-layers",
    "perturb-decode",
    "size-before-adopt",
    "adopt-raw-shader-code",
    "adopt-skip-params",
    // New at /11 (W11b): legal in a /11 session only.
    "cv-churn",
    "stale-dynamic",
    "keep-carried",
    // New at /11 with PM1.
    "perturb-instance",
    "stale-buffer",
    // New at /12: legal in a /12 session only.
    "perturb-seed",
    "drop-restart",
    // New at /12: legal in a /12 session only.
    "freeze-drop-events",
    "freeze-send-positions",
];
pub(super) const TRANSACTION_KEYS: &[&str] = &[
    "type",
    "seq",
    "frame",
    "encoding",
    "base_seq",
    "status",
    "failures",
    "unsupported",
    "default_texture_filter",
    "default_texture_repeat",
    "removed_canvases",
    "removed_items",
    "removed_textures",
    "removed_meshes",
    "removed_shaders",
    "removed_materials",
    "canvases",
    "items",
    "textures",
    "meshes",
    "shaders",
    "materials",
    "blocks",
];
pub(super) const FAILURE_KEYS: &[&str] = &["reason", "detail"];
pub(super) const UNKNOWN_ITEMS_KEYS: &[&str] = &[
    "unknown_rids",
    "withheld_items",
    "withheld_commands",
    "unknown_calls",
];
pub(super) const UNSUPPORTED_KEYS: &[&str] = &["op", "item", "reason"];
pub(super) const CANVAS_KEYS: &[&str] = &[
    "id", "origin", "role", "attached", "layer", "sublayer", "items",
];
// render-stream.md "Canvases and items": canvas_group and copy_to_backbuffer right after instance_params.
pub(super) const ITEM_KEYS: &[&str] = &[
    "id",
    "origin",
    "parent",
    "children",
    "visible",
    "draw_index",
    "z_index",
    "z_relative",
    "behind",
    "clip",
    "custom_rect",
    "visibility_layer",
    "texture_filter",
    "texture_repeat",
    "material",
    "use_parent_material",
    "instance_params",
    "canvas_group",
    "copy_to_backbuffer",
    "content_version",
    "commands",
];
// UIT: /11's optional `use_identity_transform` (only ever
// `true`), right after copy_to_backbuffer.
pub(super) const ITEM_KEYS_IDENTITY: &[&str] = &[
    "id",
    "origin",
    "parent",
    "children",
    "visible",
    "draw_index",
    "z_index",
    "z_relative",
    "behind",
    "clip",
    "custom_rect",
    "visibility_layer",
    "texture_filter",
    "texture_repeat",
    "material",
    "use_parent_material",
    "instance_params",
    "canvas_group",
    "copy_to_backbuffer",
    "use_identity_transform",
    "content_version",
    "commands",
];
pub(super) const CANVAS_GROUP_KEYS: &[&str] = &["mode", "fit_empty", "blur_mipmaps", "f"];
pub(super) const COPY_TO_BACKBUFFER_KEYS: &[&str] = &["f"];
pub(super) const PARENT_KEYS: &[&str] = &["kind", "id"];
pub(super) const ADD_RECT_KEYS: &[&str] = &["op", "aa", "f"];
pub(super) const ADD_TEXTURE_RECT_KEYS: &[&str] = &["op", "tex", "tile", "transpose", "f"];
pub(super) const ADD_TEXTURE_RECT_REGION_KEYS: &[&str] = &["op", "tex", "transpose", "clip_uv", "f"];
pub(super) const ADD_MSDF_KEYS: &[&str] = &["op", "tex", "outline", "f"];
pub(super) const UNSUPPORTED_CMD_KEYS: &[&str] = &["op", "name", "reason"];
pub(super) const ADD_LINE_KEYS: &[&str] = &["op", "aa", "f"];
pub(super) const ADD_POLYLINE_KEYS: &[&str] = &["op", "aa", "n", "colors", "f"];
pub(super) const ADD_CIRCLE_KEYS: &[&str] = &["op", "aa", "f"];
pub(super) const ADD_PRIMITIVE_KEYS: &[&str] = &["op", "tex", "n", "colors", "uvs", "f"];
pub(super) const ADD_TRIANGLE_ARRAY_KEYS: &[&str] = &[
    "op", "tex", "n", "colors", "uvs", "indices", "count", "i", "f",
];
pub(super) const ADD_NINE_PATCH_KEYS: &[&str] = &["op", "tex", "x_axis", "y_axis", "draw_center", "f"];
pub(super) const ADD_MESH_KEYS: &[&str] = &["op", "mesh", "tex", "f"];
pub(super) const ADD_SET_TRANSFORM_KEYS: &[&str] = &["op", "f"];
pub(super) const ADD_CLIP_IGNORE_KEYS: &[&str] = &["op", "ignore"];
// no floats, so no `f`.
pub(super) const ADD_MULTIMESH_KEYS: &[&str] = &["op", "multimesh", "tex"];
//
pub(super) const MULTIMESH_KEYS: &[&str] = &[
    "id",
    "origin",
    "status",
    "reason",
    "version",
    "mesh",
    "format",
    "colors",
    "custom",
    "instances",
    "visible",
    "aabb_f",
    "buffer_f",
];
pub const MULTIMESH_REASONS: &[&str] = &[
    "multimesh-3d",
    "multimesh-indirect",
    "multimesh-interpolated",
    "unknown-mesh",
    "payload-too-large",
];
pub(super) const MULTIMESH_ORIGINS: &[&str] = &["created", "adopted"];
// render-stream.md "Particles": no floats, so no `f`.
pub(super) const ADD_PARTICLES_KEYS: &[&str] = &["op", "particles", "tex"];
// render-stream.md "Particles".
pub(super) const PARTICLES_KEYS: &[&str] = &[
    "id",
    "origin",
    "status",
    "reason",
    "version",
    "mode",
    "emitting",
    "amount",
    "one_shot",
    "fixed_fps",
    "interpolate",
    "fractional_delta",
    "local",
    "draw_order",
    "transform_align",
    "trails",
    "trail_poses",
    "seed",
    "restarts",
    "emits",
    "process_requests",
    "process_material",
    "draw_passes",
    "subemitter",
    "f",
];
/// render-stream.md "Particles", in priority order.
pub const PARTICLES_REASONS: &[&str] = &[
    "particles-3d",
    "unknown-material",
    "unknown-mesh",
    "unknown-particles",
];
// PM7: an emitter that existed before arm is "adopted".
pub(super) const PARTICLES_ORIGINS: &[&str] = &["created", "adopted"];
// render-stream.md "Particles".
pub(super) const PARTICLE_EMIT_KEYS: &[&str] = &["particles", "restarts", "flags", "f"];
// render-stream.md "Particles".
pub(crate) const PROCESS_BUILTIN_KEYS: &[&str] = &[
    "kind",
    "emission_shape",
    "particle_flags",
    "textures",
    "color_ramp",
    "color_initial_ramp",
    "alpha_curve",
    "emission_curve",
    "velocity_limit_curve",
    "orbit_velocity_curve_xyz",
    "emission_color_texture",
    "sub_emitter",
    "attractor",
    "collision",
    "collision_scale",
    "turbulence",
];
// render-stream.md "Textures and variants": "variants" right after "payload_bytes".
pub(super) const TEXTURE_KEYS: &[&str] = &[
    "id",
    "origin",
    "adopted_content",
    "kind",
    "status",
    "reason",
    "version",
    "hash",
    "format",
    "source_format",
    "width",
    "height",
    "mipmaps",
    "payload_bytes",
    "variants",
    "canvas",
];
// render-stream.md "Textures and variants": the optional "size_override" right after "variants".
pub(super) const TEXTURE_KEYS_SIZE_OVERRIDE: &[&str] = &[
    "id",
    "origin",
    "adopted_content",
    "kind",
    "status",
    "reason",
    "version",
    "hash",
    "format",
    "source_format",
    "width",
    "height",
    "mipmaps",
    "payload_bytes",
    "variants",
    "size_override",
    "canvas",
];
// render-stream.md "Non-root viewports": the kind key of a `viewport` or `proxy` entry, right after
// "variants" (where /15's "size_override" stands on an ok image; the two never meet).
pub(super) const TEXTURE_KEYS_VIEWPORT: &[&str] = &[
    "id",
    "origin",
    "adopted_content",
    "kind",
    "status",
    "reason",
    "version",
    "hash",
    "format",
    "source_format",
    "width",
    "height",
    "mipmaps",
    "payload_bytes",
    "variants",
    "viewport",
    "canvas",
];
pub(super) const TEXTURE_KEYS_PROXY: &[&str] = &[
    "id",
    "origin",
    "adopted_content",
    "kind",
    "status",
    "reason",
    "version",
    "hash",
    "format",
    "source_format",
    "width",
    "height",
    "mipmaps",
    "payload_bytes",
    "variants",
    "target",
    "canvas",
];
// render-stream.md "Non-root viewports": keys in exactly this order (`meta-schema` otherwise).
pub(super) const VIEWPORT_ENTRY_KEYS: &[&str] = &[
    "id",
    "origin",
    "parent",
    "active",
    "active_seq",
    "size",
    "transparent",
    "update",
    "once_seq",
    "clear",
    "clear_seq",
    "disable_2d",
    "renders_3d",
    "hdr_2d",
    "msaa_2d",
    "canvas_cull_mask",
    "default_texture_filter",
    "default_texture_repeat",
    "snap_2d",
    "canvases",
    "f",
];
/// render-stream.md "Textures and variants": each side of a texture's logical size is in 1..=16384.
pub const SIZE_OVERRIDE_MAX: i64 = 16384;
pub(super) const CANVAS_TEXTURE_KEYS: &[&str] = &["diffuse", "filter", "repeat"];
// render-stream.md "Canvas 2D": the `canvas` object under the grant, and the grant's own keys.
pub(super) const CANVAS_TEXTURE_KEYS_MAPS: &[&str] =
    &["diffuse", "filter", "repeat", "normal", "specular", "f"];
pub(super) const CANVAS2D_KEYS: &[&str] =
    &["version", "mipmap_blend", "anisotropy", "mipmap_bias"];
pub(super) const ROOT_VIEW_KEYS: &[&str] = &["canvas_cull_mask", "snap_2d", "f"];
// render-stream.md "Meshes": "u8" right after "f".
pub(super) const MESH_KEYS: &[&str] = &[
    "id",
    "origin",
    "adopted_content",
    "status",
    "reason",
    "version",
    "f",
    "u8",
    "surfaces",
];
pub(super) const MESH_SURFACE_KEYS: &[&str] = &[
    "hash",
    "payload_bytes",
    "primitive",
    "format",
    "vertex_count",
    "index_count",
];
pub(super) const SHADER_KEYS: &[&str] = &[
    "id",
    "origin",
    "status",
    "reason",
    "version",
    "mode",
    "source",
    "hash",
    "payload_bytes",
    "builtin",
    "uses",
    "default_textures",
];
pub(super) const BUILTIN_KEYS: &[&str] = &["kind", "blend_mode", "light_mode", "particles_animation"];
pub(super) const DEFAULT_TEXTURE_KEYS: &[&str] = &["name", "index", "tex"];
pub(super) const MATERIAL_KEYS: &[&str] = &[
    "id", "origin", "status", "reason", "version", "shader", "params",
];
pub(super) const PARAM_KEYS: &[&str] = &["name", "type", "n", "tex", "f"];
pub(super) const RESOURCE_KEYS: &[&str] = &["type", "hash", "bytes", "blocks"];
pub(super) const END_KEYS: &[&str] = &["type", "transactions", "reason", "stats", "blocks"];
pub(super) const STATS_KEYS: &[&str] = &[
    "bytes_total",
    "encode_ns_total",
    "snapshot_ns_total",
    "diff_ns_total",
    "max_record_bytes",
    "full_transactions",
    "patch_transactions",
    "resource_records",
    "resource_bytes",
];
pub(super) const BLOCK_KEYS: &[&str] = &["name", "type", "count"];

pub const SESSION_BLOCK_NAMES: &[&str] = &[
    "clear_color",
    "root_canvas_xform",
    "host_visible_rect",
    "host_final_xform",
    "content_scale_factor",
];
pub(super) const SESSION_BLOCK_COUNTS: &[u64] = &[4, 6, 4, 6, 1];
pub const TRANSACTION_BLOCK_NAMES: &[&str] = &[
    "item_f32",
    "canvas_f32",
    "cmd_f32",
    "cmd_i32",
    "mesh_f32",
    "param_f64",
    "backbuffer_f32",
    "mesh_u8",
    "mm_f32",
    // /12 only, and only when non-empty.
    "pt_f32",
];
pub(super) const TRANSACTION_BLOCK_TYPES: &[BlockType] = &[
    BlockType::F32,
    BlockType::F32,
    BlockType::F32,
    BlockType::I32,
    BlockType::F32,
    BlockType::F64,
    BlockType::F32,
    BlockType::U8,
    BlockType::F32,
    BlockType::F32,
];

/// Number of required transaction blocks and index of the optional `pt_f32` block.
pub const PT_F32_BLOCK: usize = 9;

/// /16: the optional last transaction block, after every
/// /15 block (after `pt_f32` when present), type `f32`.
pub const VIEWPORT_F32_NAME: &str = "viewport_f32";

pub(super) const FAILURE_REASONS: &[&str] = &[
    "root-query-failed",
    "pre-existing-object",
    "mirror-capacity",
    "root-size-enforce-failed",
];
/// render-stream.md "Non-root viewports": /16 adds `proxy-unresolved`.
pub const TEXTURE_REASONS: &[&str] = &[
    "unsupported-format",
    "payload-too-large",
    "payload-unavailable",
    "update-shape-mismatch",
    "layered-update",
    "unknown-texture",
    "canvas-texture-channel",
    "delivery-pending",
    "proxy-unresolved",
];
pub(super) const UNSUPPORTED_RESOURCE_REASONS: &[&str] = &["canvas-texture-headless"];
/// render-stream.md "Particles": /12 adds the particles command and derived reasons.
pub(super) const ITEM_UNSUPPORTED_REASONS: &[&str] = &[
    "unsupported-op",
    "unsupported-state",
    "draw-index-tie",
    "unknown-texture",
    "unsupported-texture",
    "canvas-texture-headless",
    "unknown-mesh",
    "skinned-geometry",
    "unsupported-mesh",
    "unsupported-material",
    "unknown-material",
    "param-type",
    "unknown-multimesh",
    "unsupported-multimesh",
    "unknown-particles",
    "unsupported-particles",
];
/// render-stream.md "Session record": /16 adds the three `viewport-*`
/// reasons (legal only under `"viewports":"on"`, which the validator checks).
pub const VIEWPORT_SESSION_REASONS: &[&str] =
    &["viewport-3d", "viewport-hdr-2d", "viewport-msaa-2d"];
pub(super) const SESSION_UNSUPPORTED_REASONS: &[&str] = &[
    "non-root-viewport",
    "extra-canvas",
    "degenerate-host-size",
    "canvas-light",
    "canvas-light-directional",
    "canvas-light-shadow",
    "canvas-light-texture",
    "canvas-light-order",
    "canvas-stacking-tie",
    "canvas-repeat",
    "canvas-follow-viewport",
    "global-canvas-transform",
    "snap-2d",
    // `canvas2d` only, which the validator checks.
    "canvas-texture-channel",
    "viewport-3d",
    "viewport-hdr-2d",
    "viewport-msaa-2d",
];
pub const MESH_REASONS: &[&str] = &["mesh-format", "mesh-blend-shapes", "payload-too-large"];
pub const SHADER_REASONS: &[&str] = &[
    "shader-mode",
    "shader-screen-texture",
    "shader-sdf",
    "shader-time",
    "shader-global-uniform",
    "shader-excluded",
    "payload-too-large",
    "payload-unavailable",
    // /8, adopted entries only.
    "shader-adopt-include",
];
pub const MATERIAL_REASONS: &[&str] = &[
    "unknown-shader",
    "unknown-texture",
    "param-type",
    "param-range",
];
pub(super) const SHADER_POLICIES: &[&str] = &["source", "params", "exclude"];
pub(super) const DELIVERIES: &[&str] = &["out-of-band", "inline", "mixed"];
pub(super) const FETCHES: &[&str] = &["http", "directory", "none"];
pub(super) const AUTHS: &[&str] = &["none", "bearer"];
