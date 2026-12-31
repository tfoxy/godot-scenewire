// A tap on the RenderingServer hooks that keeps the canvas state a receiver
// needs to rebuild the frame: canvases, canvas items, their parenting and
// append order, per-item state and draw commands, and the texture
// table: every texture the capture saw created, with its wire id, version,
// status and the payload bytes the hook copied.
// The frame callback copies it into an rs::Captured (rs_captured.h:
// an rs2::Snapshot plus the payloads it names) under the lock and encodes it
// outside. The ordered state also determines which items need draw-index-tie diagnostics.
//
// The mirror is engine-free: RIDs are plain uint64 values and every value is
// already in wire form (Xform/Color4/Rect4), so the unit test drives it without
// an engine. Engine RIDs never leave this module; snapshots carry wire ids.
//
// Canvas textures: `canvas_texture_create` is a
// texture-table entry like any other (same id counter), kind Canvas, with its
// own diffuse/filter/repeat instead of a payload. A command naming a canvas
// texture resolves exactly like one naming an image (texture_ref): the engine
// never distinguishes them at the draw call.
//
// Texture identity follows exactly as the texture hook log
// (rs_resource_log.h) does, independently: one per-session id counter shared
// by images and placeholders, never reused; version 1 at creation, +1 per
// content or kind change. The checker compares the two
// (`texture-versions-current`).
//
// Two layers:
//   - grc::rs::Mirror, a self-contained object (one std::mutex, every method
//     thread-safe). Tests instantiate it directly.
//   - the mirror_* free functions, which act on one process-wide Mirror and
//     are what the hooks and the publisher call. The hook-side functions are
//     no-ops unless mirror_enable(true) was called, so with no stream the
//     hooks behave exactly as at gate -1.
//
// `frame` arguments are the hook stamp (hooks.cpp current_frame()): the
// 1-based main-loop iteration the call arrived in.
//
// `z_relative` and `behind` are mutated by
// canvas_item_set_z_as_relative_to_parent and canvas_item_set_draw_behind_parent;
// a new item still starts at the RenderingServer defaults (true, false).
//
// Unknown RIDs: under the default policy (Strict) a canvas or
// item RID the mirror never saw created is gate 0's sticky `pre-existing-object` failure. Under
// Skip (GRC_UNKNOWN_ITEM=skip) the call is counted and not applied, the RID is remembered as
// unknown until it is freed, and every known item whose parent chain reaches an unknown RID is
// kept (its state and commands are still recorded) but withheld from every snapshot until its
// parent chain is clear. A published item gets a fresh wire ID on entering a withheld subtree.
// Every item withheld in the previous snapshot gets a fresh ID on return, in ascending order
// of the old IDs. Even an unused ID may be below the highest ID a receiver has seen. An item
// created and released from withholding between snapshots keeps its creation ID.
// A flipbook begun between the last withheld snapshot and the item's return retires on return,
// and the item draws its ordinary frames.
#ifndef GRC_RS_MIRROR_H
#define GRC_RS_MIRROR_H

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "rs2_snapshot.h"
#include "rs_mirror_repeat.h"
#include "rs_skeleton_round.h"
#include "rs_captured.h"
#include "rs_once_hold.h"
#include "rs_command_digest.h"
#include "rs_command_pool.h"
#include "rs_globals.h"
#include "rs_resource_log.h"
#include "rs_rid_map.h"
#include "rs_refusal.h"
#include "rs_texture_delivery.h"
#include "rs_variant.h"
#include "rs_payload_rest.h"

namespace grc {
namespace rs {

namespace stills { struct Binding; struct Ids; }

// Counters that are not on the wire. Read for evidence and tests.
struct MirrorStats {
  std::uint64_t free_unknown = 0;          // free() of a RID the mirror does not know (textures, meshes, ...)
  std::uint64_t dropped_omit_update = 0;   // mutations not applied because of the omit-update sabotage
  std::uint64_t dropped_omit_op = 0;       // taps not applied because of the omit-op sabotage
  std::uint64_t dropped_capacity = 0;      // creates/commands not applied because a cap was hit
  std::uint64_t ignored_untracked = 0;     // calls on an item that was not tracked because of the cap
  std::uint64_t live_canvases = 0;         // root canvas included
  std::uint64_t live_items = 0;
  // Gate 2 (G2b2).
  std::uint64_t live_textures = 0;           // table entries, tombstones included
  std::uint64_t texture_update_unknown = 0;  // texture_2d_update of a RID never seen created
  std::uint64_t texture_payload_bytes = 0;   // distinct payload bytes the table holds now
  // Gate 5 (G5e).
  std::uint64_t live_meshes = 0;          // mesh-table entries, tombstones included
  std::uint64_t mesh_unknown = 0;         // a mesh tap naming a RID the table does not know
  std::uint64_t mesh_payload_bytes = 0;   // distinct GRM1 payload bytes the table holds now
  // W11b (render-stream/11 only; zero otherwise).
  std::uint64_t meshes_dynamic = 0;        // dynamic mesh entries now
  std::uint64_t mesh_promotions = 0;       // meshes made dynamic so far
  std::uint64_t mesh_content_changes = 0;  // content changes counted (hook calls)
  // /11 content_version digests computed (an item's list really
  // changed, or its first publication) and re-records whose list matched the published one (no
  // digest; the published list is kept).
  std::uint64_t cv_digests = 0;
  std::uint64_t cv_rerecords_kept = 0;
  // Lazy mesh surfaces: SHA-256s the mirror computed over mesh
  // surface payloads (a hash is computed only when something reads it, then kept until the bytes
  // change), the share of them over surfaces of dynamic meshes (0 on a /11 host whose hook log is
  // off and that has no viewer below /11), and the payload copies region updates made (one per
  // surface per snapshot that published its bytes, copy-on-write).
  std::uint64_t mesh_surface_hashes = 0;
  std::uint64_t dynamic_surface_hashes = 0;
  std::uint64_t mesh_payload_copies = 0;
  // PM1 (render-stream/11 with the multimesh hooks only; zero otherwise).
  std::uint64_t live_multimeshes = 0;     // multimesh table entries now, tombstones included
  std::uint64_t multimesh_unknown = 0;    // a multimesh tap naming a RID the table does not know
  std::uint64_t multimesh_rejected = 0;   // taps the engine refuses (GLES3's checks): no change
  std::uint64_t multimesh_unchanged = 0;  // accepted taps that changed nothing (an idle emitter)
  // PM5 (render-stream/12 with the particles hooks only; zero otherwise).
  std::uint64_t live_particles = 0;      // particles table entries now, tombstones included
  std::uint64_t particles_unknown = 0;   // a particles tap naming a RID the table does not know
  std::uint64_t ppm_resolved = 0;        // particles-mode shaders keyed by the builtin so far
  // Gate 5.5 (G55d).
  std::uint64_t live_shaders = 0;
  std::uint64_t recover_index = 0;  // live unknown-texture dependents (evidence only)
  std::uint64_t live_materials = 0;
  std::uint64_t shader_payload_bytes = 0;  // distinct GRP1 payload bytes the table holds now
  std::uint64_t material_unknown = 0;      // a shader/material tap naming a RID the table lacks
  //  (Skip only; all zero under Strict).
  std::uint64_t unknown_calls = 0;       // hook calls that named an unknown canvas/item RID
  std::uint64_t unknown_rids_named = 0;  // distinct unknown RIDs ever named (freed ones included)
  std::uint64_t unknown_rids = 0;        // unknown RIDs named and not freed, now
  std::uint64_t withheld_items = 0;      // known items withheld from publication, now
  std::uint64_t rekeyed_items = 0;       // fresh item IDs assigned on entry to a withheld subtree or return
  // Persistent item and canvas tables: items a snapshot visited
  // because something marked them (dirty, gone, or entering or leaving a withheld subtree), the
  // entries it replaced because their published state really changed, the snapshots that rebuilt
  // every item (the first, or a whole-table change), those whose derived item-level entries were
  // recomputed for every item (an input another item reads moved), and the shadow oracle's
  // account (GRC_HC_SHADOW=1): snapshots it compared and those that differed.
  std::uint64_t hc_items_visited = 0;
  std::uint64_t hc_items_republished = 0;
  std::uint64_t hc_full_rebuilds = 0;
  std::uint64_t hc_derived_all = 0;
  std::uint64_t hc_dirty_marks_dropped = 0;  // the hc-skip-dirty sabotage only
  // HC4b: resource entries (textures, meshes, shaders, materials) a snapshot visited and those it
  // replaced or removed, and the texture marks hc-skip-dirty-texture dropped.
  std::uint64_t hc_resources_visited = 0;
  std::uint64_t hc_resources_republished = 0;
  std::uint64_t hc_dirty_marks_dropped_textures = 0;
  std::uint64_t hc_shadow_checked = 0;
  std::uint64_t hc_shadow_mismatches = 0;
  // VS2 (render-stream.md "Non-root viewports"; zero unless viewports are live):
  // the evidence block stream.gate8.viewports, field for field.
  std::uint64_t created = 0;    // viewports viewport_create made
  std::uint64_t adopted = 0;    // viewports adopt_viewport made
  std::uint64_t freed = 0;      // viewports free() removed
  std::uint64_t proxies = 0;    // proxy entries made (texture_proxy_create, adopt_proxy, default proxies)
  std::uint64_t proxies_bound_rid = 0;          // bound through a render-target RID
  std::uint64_t proxies_bound_adjacency = 0;    // bound through the constructor's call adjacency
  std::uint64_t proxies_bound_texture = 0;      // bound to a known non-proxy texture
  std::uint64_t proxies_bound_node_route = 0;   // bound later by proxy_node_route_result
  std::uint64_t proxies_adopted = 0;            // adopt_proxy / default proxies bound to a viewport
  std::uint64_t proxies_unresolved = 0;         // transitions into proxy-unresolved
  std::uint64_t unresolved_now = 0;             // unresolved proxy entries now (computed by stats())
  std::uint64_t node_route_tried = 0;           // proxy_node_route_result calls (once per pointing)
  std::uint64_t node_route_scan_items = 0;      // items visited looking for a proxy's consumers
  std::uint64_t unknown_viewport_calls = 0;     // live calls naming an unknown non-root viewport
  std::uint64_t renders_3d = 0;                 // viewports whose renders_3d was ever true
};

// What a mesh hook hands the mirror for one surface: the hook
// log's description of it (rs_resource_log.h: status, reason, primitive, format, counts, hash)
// and, when its status is "ok", the render-stream-mesh/1 payload the hook encoded from the whole
// SurfaceData (or, after a region update, from its own retained buffers with the update applied).
struct MeshSurfaceInput {
  MeshSurfaceCopy copy;
  PayloadPtr bytes;
};

// one applied region update as the hook hands it to the mirror --
// `size` bytes at `data`, to be written at byte `offset` of the surface's GRM1 payload (the hook
// adds the header, the meta and the geometry block to the buffer's own offset). The mirror applies
// it to its own copy of the payload; nothing is re-encoded or hashed at the hook.
struct MeshRegionWrite {
  std::size_t offset = 0;
  const std::uint8_t *data = nullptr;
  std::size_t size = 0;
  // Instead of a write: the surface is refused (mesh-format) from this update on, an update of a
  // converted surface that cannot be converted.
  bool refuse = false;
};

// What a shader-code hook hands the mirror: the hook log's
// classification of the code (rs_resource_log.h ShaderCopy: status, reason, mode, uses, builtin,
// hash, payload_bytes) and, whenever the hook built one (copy.hash non-empty), the whole GRP1
// payload, shared like a texture's.
struct ShaderCodeInput {
  ShaderCopy copy;
  PayloadPtr bytes;
};

namespace flipbooks { struct Target; struct Image; }

// A CanvasTexture's shading parameters, as canvas_texture_set_shading_parameters takes them; the
// defaults are Godot's (canvas2d carries them, render-stream.md "Canvas texture maps").
struct CanvasShading {
  rs2::Color4 color = {1.0f, 1.0f, 1.0f, 1.0f};
  float shininess = 1.0f;
};

class Mirror {
 public:
  Mirror();
  // The process-wide mirror (mirror_instance()). Only it copies its omit-op state into the
  // texture-release hot line (rs_texture_release.h kMirrorOmitArmed), so a scratch or test Mirror
  // never clears the bit under the live one.
  struct ProcessWide {};
  explicit Mirror(ProcessWide);

  // Forgets everything and starts a new session: canvas 1 (the root, origin
  // root-query, attached) exists with no RIDs bound, ids restart, failures and
  // session-level unsupported entries are cleared (the degenerate-host-size
  // flag included), and the sabotages (drop frame, omit-op, perturb-glyph, perturb-vertex) and
  // the canvas-texture-created flag (D11) are reset. The
  // epoch is not reset: it advances by one, so it never repeats a value.
  void reset();

  // Binds the root viewport and root canvas RIDs from the arm-time root query
  // and sets canvas 1's transform. A zero RID binds nothing (never matches).
  void set_root(std::uint64_t viewport_rid, std::uint64_t canvas_rid, const rs2::Xform &canvas_xform);

  // Sticky capture failure `root-query-failed` with `detail` (the failed step).
  void fail_root_query(const std::string &detail);

  // Sticky capture failure `root-size-enforce-failed` with `detail`
  // (enforce-min-size could not make the host
  // size match).
  void fail_root_size_enforce(const std::string &detail);

  // While on, every snapshot's `unsupported` starts with the session-level
  // entry {op:"root_viewport_size", item:null, reason:"degenerate-host-size"}
  // (present exactly when
  // host_size_status != match, and the first session-level entry). Survives
  // until reset().
  void set_degenerate_host_size(bool on);

  // Strict (the reset() default) or Skip. Set once at arm, before
  // the first hook call is expected; survives until reset(). Under Skip every snapshot carries
  // Snapshot::unknown_items (present, zeros included).
  void set_unknown_item_policy(rs2::UnknownItemPolicy policy);

  // A headless host: the dummy storage's
  // canvas_texture_allocate() returns RID() (servers/rendering/dummy/storage/texture_storage.h:54),
  // so a CanvasTexture's draws name RID(). While on, a texture-rect draw naming RID() becomes an
  // `unsupported` command with reason `canvas-texture-headless` instead of `tex: null` (which would
  // replay as the engine's white default texture). Survives until reset().
  void set_canvas_texture_headless(bool on);

  // omit-update sabotage: mutations stamped exactly `frame` are not applied
  // (identity bookkeeping -- canvas_create, canvas_item_create, free -- always
  // is). 0 disables it.
  void set_drop_frame(std::uint64_t frame);

  // omit-op sabotage: every tap whose RenderingServer
  // method name equals `op` and whose frame is >= `from_frame` is not applied,
  // identity ops included (`free`, `canvas_item_create`, `canvas_create`).
  // An empty `op` disables it. The names are those listed on each tap below.
  void set_omit_op(const std::string &op, std::uint64_t from_frame);

  // perturb-glyph sabotage: from
  // `from_frame` on, every add_texture_rect_region and add_msdf_texture_rect_region the mirror
  // records gets +0.25 on rect.x; the engine still gets the true arguments. 0 disables it.
  void set_perturb_glyph(std::uint64_t from_frame);

  // Mutation epoch: advanced by
  // every tap call that passes the sabotage checks (not by dropped ones;
  // also not by a free() of a RID the mirror does not track, which changes
  // nothing), and by every session-level setter above. "Changed since a
  // snapshot" is one comparison of two epochs.
  std::uint64_t epoch() const;

  // --- hook taps (every one is forwarded to the engine by the caller) --------
  // The omit-op name of each tap is its RenderingServer method name: the
  // method itself for canvas_create, canvas_item_create, the viewport_* taps,
  // canvas_item_clear, canvas_item_add_rect, the texture taps
  // (texture_2d_create, texture_2d_update, texture_replace, ...) and the
  // texture-rect draws; `free` for free_rid; and
  // canvas_item_<name> for each set_<name> tap (canvas_item_set_parent, ...,
  // canvas_item_set_material, canvas_item_set_z_as_relative_to_parent,
  // canvas_item_set_draw_behind_parent).
  void canvas_create(std::uint64_t rid, std::uint64_t frame);
  void canvas_item_create(std::uint64_t rid, std::uint64_t frame);
  void free_rid(std::uint64_t rid, std::uint64_t frame);
  // free_rid, unless the RID is a multimesh (with `multimeshes`) or an emitter (with `particles`),
  // whose frees report a verdict: then false, and nothing happened. One lock for the free hook.
  bool free_rid_unless(std::uint64_t rid, std::uint64_t frame, bool multimeshes, bool particles);

  // the arm-time adoption walk's entry points. Each registers an
  // object that already existed when the capture armed, exactly as canvas_create /
  // canvas_item_create would, but with origin `adopted`; its state then arrives through the same
  // setters the hooks call (rs_adopt.cpp), so adoption declares exactly what the hooks would have.
  void adopt_canvas(std::uint64_t rid, std::uint64_t frame);
  void adopt_item(std::uint64_t rid, std::uint64_t frame);

  // D13: the live-item and per-item command caps (GRC_MIRROR_MAX_ITEMS, GRC_MIRROR_MAX_COMMANDS;
  // defaults rs2::kMaxLiveItems and rs2::kMaxCommandsPerItem). reset() restores the defaults;
  // set once at arm, before the root query.
  void set_caps(std::size_t max_items, std::size_t max_commands);

  void viewport_attach_canvas(std::uint64_t viewport, std::uint64_t canvas, std::uint64_t frame);
  void viewport_set_canvas_transform(std::uint64_t viewport, std::uint64_t canvas,
                                     const rs2::Xform &xform, std::uint64_t frame);

  void set_parent(std::uint64_t item, std::uint64_t parent, std::uint64_t frame);
  void set_transform(std::uint64_t item, const rs2::Xform &xform, std::uint64_t frame);
  void set_modulate(std::uint64_t item, const rs2::Color4 &color, std::uint64_t frame);
  void set_self_modulate(std::uint64_t item, const rs2::Color4 &color, std::uint64_t frame);
  void set_visible(std::uint64_t item, bool visible, std::uint64_t frame);
  void set_clip(std::uint64_t item, bool clip, std::uint64_t frame);
  void set_custom_rect(std::uint64_t item, bool enabled, const rs2::Rect4 &rect,
                       std::uint64_t frame);
  void set_visibility_layer(std::uint64_t item, std::uint32_t layer, std::uint64_t frame);
  void set_z_index(std::uint64_t item, std::int32_t z, std::uint64_t frame);
  void set_draw_index(std::uint64_t item, std::int32_t index, std::uint64_t frame);
  // canvas_item_set_z_as_relative_to_parent / _draw_behind_parent.
  void set_z_relative(std::uint64_t item, bool relative, std::uint64_t frame);
  void set_behind(std::uint64_t item, bool behind, std::uint64_t frame);
  // LAR3: true when the call left the item naming a material RID the table does not know (the
  // hooks then adopt a registered one and repeat the call).
  bool set_material(std::uint64_t item, std::uint64_t material, std::uint64_t frame);
  void set_skeleton_grids(skeleton::Grids grids);
  void skeleton_create(std::uint64_t rid);
  void skeleton_allocate(std::uint64_t rid, int count, bool two_d);
  void skeleton_base(std::uint64_t rid, const float *value);
  void skeleton_bones(std::uint64_t rid, const std::int32_t *bones, const float *values,
                      std::size_t count);
  std::vector<float> skeleton_pose(std::uint64_t rid) const;

  // Outside version 2 or without a known 2D allocation, a non-null skeleton is
  // reported in Snapshot::unsupported only, as a non-null material is -- its own op name,
  // {"op":"canvas_item_attach_skeleton","reason":"unsupported-state"} -- never content_version.
  void attach_skeleton(std::uint64_t item, std::uint64_t skeleton, std::uint64_t frame);

  // canvas_item_clear: empties the commands, bumps content_version and resets
  // `clip` to false, as the engine's Item::clear() does;
  // `custom_rect` is kept.
  void clear(std::uint64_t item, std::uint64_t frame);
  void add_rect(std::uint64_t item, const rs2::Rect4 &rect, const rs2::Color4 &color,
                bool antialiased, std::uint64_t frame);
  // Any other hooked canvas_item_add_*; `op` is the RenderingServer method name
  // (stored by value), which is also its omit-op name.
  void add_unsupported(std::uint64_t item, const char *op, std::uint64_t frame);

  // --- textures ----------
  //
  // canvas_item_add_texture_rect(_region): `texture` is the engine RID the
  // command names. A RID the mirror knows becomes its wire id; RID() becomes
  // `tex: null` (the engine's default white texture), or on a headless host
  // (set_canvas_texture_headless) an `unsupported` command with reason
  // `canvas-texture-headless`; any other RID becomes an
  // `unsupported` command with reason `unknown-texture` (render-stream.md "Draw commands"). Both bump content_version like add_rect.
  //
  // With `known_only`, these and add_mesh record nothing and return false when a resource they
  // name is unknown (RID() counts as known): the hook then materializes it and calls again. The
  // test and the record share one lock. Every other call returns true.
  bool add_texture_rect(std::uint64_t item, const rs2::Rect4 &rect, std::uint64_t texture,
                        bool tile, const rs2::Color4 &modulate, bool transpose,
                        std::uint64_t frame, bool known_only = false);
  bool add_texture_rect_region(std::uint64_t item, const rs2::Rect4 &rect, std::uint64_t texture,
                               const rs2::Rect4 &src, const rs2::Color4 &modulate,
                               bool transpose, bool clip_uv, std::uint64_t frame,
                               bool known_only = false);
  // canvas_item_add_msdf_texture_rect_region
  // (render-stream.md "Draw commands"): the /3 command with the engine's int outline_size, px_range
  // and scale; the same texture, unknown-texture, canvas-texture-headless, omit-op and
  // pre-existing-object rules as add_texture_rect_region.
  bool add_msdf_texture_rect_region(std::uint64_t item, const rs2::Rect4 &rect,
                                    std::uint64_t texture, const rs2::Rect4 &src,
                                    const rs2::Color4 &modulate, std::int32_t outline_size,
                                    float px_range, float scale, std::uint64_t frame,
                                    bool known_only = false);

  // --- render-stream/4 immediate geometry (render-stream.md "Draw commands") --------------------------------------------------------------------------------
  //
  // Each tap records the RenderingServer call argument for argument (every array whole, copied
  // by the hook on the calling thread), never its server-side lowering (D3), and bumps
  // content_version like add_rect. The omit-op name of each is its RenderingServer method name
  // (canvas_item_add_line, ...). `texture` arguments follow D11: a RID the mirror knows becomes
  // its wire id, an unknown non-null RID an `unsupported` command with `unknown-texture`, and
  // RID() becomes `tex: null` -- unless this is a headless host on which the session has already
  // created a canvas texture (canvas_texture_create), whose RID() is ambiguous with "no
  // texture": from then on every such op naming RID() is `unsupported` with
  // `canvas-texture-headless`. From set_perturb_vertex's frame on, the first point's x of every
  // add_line (from), add_polyline, add_multiline, add_primitive, add_polygon and
  // add_triangle_array gains +1.0 in the recorded command (Q3c); the engine is unaffected.
  void add_line(std::uint64_t item, const rs2::Point2 &from, const rs2::Point2 &to,
                const rs2::Color4 &color, float width, bool antialiased, std::uint64_t frame);
  // add_polyline and (multiline = true) add_multiline: width, aa, every point and colour as given.
  void add_polyline(std::uint64_t item, std::vector<rs2::Point2> points,
                    std::vector<rs2::Color4> colors, float width, bool antialiased, bool multiline,
                    std::uint64_t frame);
  void add_circle(std::uint64_t item, const rs2::Point2 &position, float radius,
                  const rs2::Color4 &color, bool antialiased, std::uint64_t frame);
  // add_primitive and (polygon = true) add_polygon: points, colours and UVs as given.
  void add_primitive(std::uint64_t item, std::vector<rs2::Point2> points,
                     std::vector<rs2::Color4> colors, std::vector<rs2::Point2> uvs,
                     std::uint64_t texture, bool polygon, std::uint64_t frame);
  // add_triangle_array: `skinned` (non-empty bones or weights) makes it `unsupported` with
  // `skinned-geometry` (D16); `count` is carried verbatim.
  void add_triangle_array(std::uint64_t item, std::vector<std::int32_t> indices,
                          std::vector<rs2::Point2> points, std::vector<rs2::Color4> colors,
                          std::vector<rs2::Point2> uvs, bool skinned, std::uint64_t texture,
                          std::int32_t count, std::uint64_t frame);
  // add_nine_patch: the engine's NinePatchAxisMode ints (0 stretch, 1 tile, 2 tile_fit; anything
  // else is recorded as an `unsupported-op` command).
  void add_nine_patch(std::uint64_t item, const rs2::Rect4 &rect, const rs2::Rect4 &source,
                      std::uint64_t texture, const rs2::Point2 &margin_tl,
                      const rs2::Point2 &margin_br, std::int32_t x_axis, std::int32_t y_axis,
                      bool draw_center, const rs2::Color4 &modulate, std::uint64_t frame);
  // add_set_transform / add_clip_ignore: ordered command-list state (D9, D10). The mirror keeps
  // no transform or clip-ignore state of its own: a receiver that replays the commands in order
  // reproduces the engine's per-item draw transform (reset per item, replaced not composed).
  void add_set_transform(std::uint64_t item, const rs2::Xform &transform, std::uint64_t frame);
  void add_clip_ignore(std::uint64_t item, bool ignore, std::uint64_t frame);

  // perturb-vertex sabotage; 0 disables it.
  // It also moves the first vertex's x of every mesh surface payload the mirror takes
  // from its frame on (a new copy, re-hashed); the hook log keeps the true hash.
  void set_perturb_vertex(std::uint64_t from_frame);

  // P3-TM (render-stream.md "Transaction record"): a /10 session carries the host's shader time.
  // set_carry_shader_time(true) once before arming; set_shader_time() at every frame callback,
  // before the snapshot. Each snapshot whose state holds an `ok` shader reading TIME carries the
  // value, and a new value is a mirror change (the epoch moves) only while such a shader exists, so
  // a TIME-free session is unchanged.
  void set_carry_shader_time(bool carry);
  void set_shader_time(double time);

  // Set the mesh policy once before arming. It survives reset(). Snapshots carry:
  //   - dynamic meshes. A content change is a hook call that changes a mesh's surface bytes (a
  //     region update whose re-encoded payload hashes differently, a surface added or removed, a
  //     clear of a mesh with surfaces), counted once per host frame and never in the frame the
  //     mesh was created in. Under `auto` a mesh becomes dynamic at its second change frame within
  //     `frames` frames (f2 - f1 <= frames); under `all` at its first snapshot with content. Only
  //     an `ok` mesh with at least one surface and bodies totalling at most `max_bytes` is
  //     promoted, decided at the snapshot. It stays dynamic until freed. Each dynamic surface
  //     carries its body (the GRM1 payload without its 12-byte header and meta, shared), and the
  //     mesh its content serial, which moves exactly at each content change.
  //   - a stable content_version: every item's is a 53-bit digest of its encoded command list
  //     (rs2_codec.h encode_command_list), so equal lists carry equal versions whatever lies
  //     between them, and a list that differs moves it.
  //     An item whose counter moved since its digest compares its list with the published
  //     one (rs2_diff.h command_lists_equal_bits); equal, it publishes that very list and digest.
  // `cv_churn` publishes the mirror's own counter, which advances on every re-record.
  // `stale_dynamic_frame` freezes the content serial of the first dynamic mesh that
  // changes at or after that frame, so its patches leave `u8` null over changed bytes;
  // `rerecord_stale` (GRC_HC_SABOTAGE=rerecord-stale) takes a re-record
  // with the same command kinds as identical, so one differing float keeps the stale list.
  struct V11Options {
    rs2::MeshDynamicPolicy mesh_dynamic;
    bool cv_churn = false;
    std::uint64_t stale_dynamic_frame = 0;  // 0: off
    bool rerecord_stale = false;
  };
  void set_v11(const V11Options &options);

  // Whether diagnostics read the SHA-256 of dynamic mesh surfaces. Set before each snapshot,
  // true by default and after reset(). Without a reader, the surface uses a capture-local
  // key (MeshSurface::hash_is_key) and is in no payload map, name index or serving view, only in
  // Captured::keyed_bytes. Static meshes always use a content hash.
  // The stale-dynamic sabotage always hashes (its patches compare them, as before HC3).
  void set_dynamic_hash_readers(bool readers, bool serving = true);

  // --- multimeshes (PM1) -------------------
  //
  // Set once before arming (survives reset(), like set_v11). `enabled` exactly when the session is
  // /11 and the capture planned the twelve multimesh hooks (hooks.h multimesh_hooks_planned()):
  // then add_multimesh records the /11 command and the snapshots carry the multimesh table;
  // disabled, every tap below is a no-op and every snapshot is what it was before PM1.
  //
  // The table keeps a shadow of each multimesh as GLES3's mesh storage holds it
  // (drivers/gles3/storage/mesh_storage.cpp _multimesh_*), in multimesh_set_buffer's own float
  // layout (per instance the transform, 8 floats for 2d and 12 for 3d, then colour RGBA when
  // colors, then custom RGBA when custom: GLES3's half-float packing is its own, not the wire's).
  // A call the engine refuses (an unknown multimesh, a size-mismatched set_buffer, an index out of
  // range, a setter of the wrong format or a format the multimesh does not use, a visible count
  // outside -1..instances, a negative instance count or an unknown format) changes nothing.
  // `version` starts at 1 and moves by 1 on every accepted call that changes the state (rule 2):
  // allocate always; set_buffer and the instance setters only when a float changes by bit
  // pattern; set_mesh, set_visible_instances, set_custom_aabb and set_physics_interpolated only on
  // a new value; set_buffer_interpolated and free always. The buffer serial moves whenever the
  // shadow's bytes change (and, under `stale_buffer_frame`, never again for the first multimesh
  // whose buffer changes at or after that frame: sabotage stale-buffer). A multimesh whose buffer
  // would exceed `max_payload_bytes` keeps no shadow (`payload-too-large`, every accepted
  // buffer call then moves the version). allocate_data with GLES3's identical shape keeps the
  // buffer (GLES3 returns early), otherwise the buffer is zeros and `visible` is clamped to the
  // new count (MIN, so -1 stays -1); it clears multimesh_set_buffer_interpolated's reason.
  struct MultimeshOptions {
    bool enabled = false;
    std::uint64_t max_payload_bytes = 64ull << 20;  // resources.max_payload_bytes
    std::uint64_t stale_buffer_frame = 0;           // 0: off
    bool state_notes = false;  // keep a MultimeshStateNote per moved version (the hook log's)
  };
  void set_multimesh(const MultimeshOptions &options);
  const MultimeshOptions &multimesh_options() const { return mm_options_; }

  // What one multimesh tap did: the hook log's `id` and `accepted` (rs_resource_log.h).
  struct MultimeshCall {
    bool known = false;     // the RID names a live multimesh of the table
    std::uint32_t id = 0;   // its wire id (0 when unknown)
    bool accepted = false;  // the engine accepts the call (false for an unknown RID too)
    bool changed = false;   // the version moved
    bool omitted = false;   // the omit-op sabotage dropped it from the mirror
    std::uint64_t version = 0;  // the version after the call (0 when unknown)
  };
  MultimeshCall multimesh_create(std::uint64_t rid, std::uint64_t frame);
  // `format` is RS::MultimeshTransformFormat (0 2d, 1 3d).
  MultimeshCall multimesh_allocate_data(std::uint64_t rid, std::int32_t instances,
                                        std::int32_t format, bool colors, bool custom,
                                        bool indirect, std::uint64_t frame);
  MultimeshCall multimesh_set_mesh(std::uint64_t rid, std::uint64_t mesh, std::uint64_t frame);
  // Transform3D as the engine lays it out (basis rows, each followed by its origin component).
  MultimeshCall multimesh_instance_set_transform(std::uint64_t rid, std::int32_t index,
                                                 const std::array<float, 12> &transform,
                                                 std::uint64_t frame);
  MultimeshCall multimesh_instance_set_transform_2d(std::uint64_t rid, std::int32_t index,
                                                    const rs2::Xform &transform,
                                                    std::uint64_t frame);
  MultimeshCall multimesh_instance_set_color(std::uint64_t rid, std::int32_t index,
                                             const rs2::Color4 &color, std::uint64_t frame);
  MultimeshCall multimesh_instance_set_custom_data(std::uint64_t rid, std::int32_t index,
                                                   const rs2::Color4 &color, std::uint64_t frame);
  MultimeshCall multimesh_set_custom_aabb(std::uint64_t rid, const std::array<float, 6> &aabb,
                                          std::uint64_t frame);
  MultimeshCall multimesh_set_buffer(std::uint64_t rid, const float *data, std::size_t count,
                                     std::uint64_t frame);
  MultimeshCall multimesh_set_buffer_interpolated(std::uint64_t rid, const float *data,
                                                  std::size_t count, std::size_t prev_count,
                                                  std::uint64_t frame);
  MultimeshCall multimesh_set_physics_interpolated(std::uint64_t rid, bool interpolated,
                                                   std::uint64_t frame);
  MultimeshCall multimesh_set_visible_instances(std::uint64_t rid, std::int32_t visible,
                                                std::uint64_t frame);
  // free() of a multimesh RID (free_rid's multimesh branch, also reachable through free_rid):
  // version + 1, a `freed` tombstone while an add_multimesh names it, gone otherwise.
  MultimeshCall multimesh_free(std::uint64_t rid, std::uint64_t frame);
  bool knows_multimesh(std::uint64_t rid) const;
  // PM9 (late-arm multimesh adoption): a multimesh that existed before arm, adopted at its first
  // add_multimesh from the RenderingServer's read-backs (rs_adopt.cpp adopt_multimesh_ref), as the
  // multimesh_* calls would have declared it: origin `adopted`, version 1, one buffer serial.
  // `mesh` is a RID the mirror must already know (an unknown one is the entry's usual reason).
  struct MultimeshAdopt {
    std::int32_t instances = 0;
    std::int32_t format = 0;  // RS::MultimeshTransformFormat (0 2d, 1 3d)
    bool colors = false;
    bool custom = false;
    bool indirect = false;  // LAR2: recorded (an indirect multimesh is `multimesh-indirect`, as born)
    std::int32_t visible = -1;
    std::uint64_t mesh = 0;
    std::array<float, 6> custom_aabb = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    std::vector<float> buffer;
  };
  MultimeshCall multimesh_adopt(std::uint64_t rid, MultimeshAdopt a, std::uint64_t frame);
  // canvas_item_add_multimesh at /11 (rule 7): {"op":"add_multimesh","multimesh","tex"} (`tex`
  // per D11); a multimesh RID the table does not know becomes an `unsupported` command with
  // `unknown-multimesh`. Bumps content_version like every command. Only when enabled (the hook
  // records /10's unsupported-op command otherwise).
  void add_multimesh(std::uint64_t item, std::uint64_t multimesh, std::uint64_t texture,
                     std::uint64_t frame);
  // Rule 12's `state` lines: one per multimesh whose version moved since its last note, taken at
  // each snapshot (with `state_notes`), stamped with the snapshot's frame. `entry` is the
  // multimesh as a table would carry it; `shadow` its shadow buffer (null when it keeps none).
  struct MultimeshStateNote {
    std::uint64_t frame = 0;
    std::uint64_t rid = 0;  // 0 once freed
    rs2::MultimeshEntry entry;
    std::shared_ptr<const std::vector<float>> shadow;
  };
  std::vector<MultimeshStateNote> take_multimesh_states();

  // --- particles (PM5; render-stream.md "Particles") --------------
  //
  // Set once before arming (survives reset()). `enabled` exactly when the session is /12 and the
  // capture planned the 33 particles hooks (hooks.h hooks_particles_planned()): add_particles then
  // records /12's command and snapshots carry the particles table and the emit log; disabled,
  // every tap is a no-op and every snapshot is what it was before PM5.
  //
  // Each emitter is modelled on GLES3's ParticlesStorage::Particles defaults
  // (drivers/gles3/storage/particles_storage.h) plus the fields /12 carries that GLES3 ignores
  // (trails, sub-emitter, emits). A call naming an unknown RID changes nothing; set_draw_passes
  // with a negative count and set_draw_pass_mesh outside the pass list are refused (ERR_FAIL).
  // `version` starts at 1 and moves by 1 on every accepted call that changes the entry (a JSON
  // field, or a float by bit pattern); restart, emit and request_process_time always move it.
  struct ParticlesOptions {
    bool enabled = false;
    bool state_notes = false;            // keep a ParticlesStateNote per moved version
    std::uint64_t drop_restart_frame = 0;  // sabotage drop-restart (0: off)
    std::uint64_t drop_events_frame = 0;   // sabotage freeze-drop-events (0: off)
    std::uint64_t send_positions_frame = 0;  // sabotage freeze-send-positions (0: off)
  };
  void set_particles(const ParticlesOptions &options);
  const ParticlesOptions &particles_options() const { return pt_options_; }
  // The calls, rendering_server.h:770-842 (create and free have their own entry points).
  enum class ParticlesOp : std::uint8_t {
    SetMode, SetEmitting, SetAmount, SetAmountRatio, SetLifetime, SetOneShot, SetPreProcessTime,
    RequestProcessTime, SetExplosivenessRatio, SetRandomnessRatio, SetCustomAabb, SetSpeedScale,
    SetUseLocalCoordinates, SetProcessMaterial, SetFixedFps, SetInterpolate, SetFractionalDelta,
    SetCollisionBaseSize, SetSeed, SetTransformAlign, SetTrails, SetTrailBindPoses,
    RequestProcess, Restart, SetSubemitter, Emit, SetDrawOrder, SetDrawPasses, SetDrawPassMesh,
    SetEmissionTransform, SetEmitterVelocity, SetInterpToEnd,
  };
  // One call's arguments: `i` an int/enum/bool (or the pass index), `rid` a RID argument, `f` the
  // floats in wire order (a double already rounded to float32; a transform as 12, an AABB as 6, a
  // vector as 3, the trail poses 12 each, an emit's 23), `flags` an emit's flags.
  struct ParticlesArgs {
    std::int64_t i = 0;
    std::uint64_t rid = 0;
    std::vector<float> f;
    std::uint32_t flags = 0;
  };
  // What one particles tap did: the hook log's `id`, `accepted` and, for an emit, `restarts`.
  struct ParticlesCall {
    bool known = false;
    std::uint32_t id = 0;
    bool accepted = false;
    bool changed = false;
    bool omitted = false;
    std::uint64_t version = 0;
    std::uint64_t restarts = 0;   // particles_emit: the emitter's restarts counter at the call
    std::uint32_t ref_id = 0;     // a RID argument's wire id (0: unknown or none)
  };
  ParticlesCall particles_create(std::uint64_t rid, std::uint64_t frame);
  ParticlesCall particles_call(std::uint64_t rid, ParticlesOp op, const ParticlesArgs &args,
                               std::uint64_t frame);
  // free() of an emitter: version + 1, a `freed` tombstone while still named, gone otherwise.
  ParticlesCall particles_free(std::uint64_t rid, std::uint64_t frame);
  bool knows_particles(std::uint64_t rid) const;
  // PM7, LAR5: an emitter that existed before arm, adopted
  // at its first add_particles from the registry's record of every setter the hooks saw
  // (rs_adopt.cpp adopt_particles_ref): its configuration as the engine declared it, origin
  // `adopted`, the constructor's one restart (a joiner's emitter starts fresh). `material`,
  // `passes` and `subemitter` are RIDs the mirror should already know (an unknown material or pass
  // mesh is the entry's usual reason; an unknown subemitter is left null, linked later by
  // particles_call SetSubemitter).
  struct ParticlesAdopt {
    bool mode_2d = false;
    bool emitting = false;
    bool one_shot = false;
    bool interpolate = true;
    bool fractional_delta = false;
    bool local = false;
    bool trails = false;
    std::int32_t amount = 0;
    std::int32_t fixed_fps = 30;
    std::int32_t draw_order = 0;
    std::int32_t transform_align = 0;
    std::uint32_t seed = 0;
    std::uint64_t material = 0;
    std::vector<std::uint64_t> passes;  // draw-pass mesh RIDs
    std::uint64_t subemitter = 0;
    std::vector<float> floats;  // 31 + 12 x trail poses, wire order
  };
  // LAR5: the base float slots a setter writes (offset, count), as particles_call writes them;
  // false for a setter that writes none. The registry records the same slots (hooks.cpp).
  static bool particles_float_slots(ParticlesOp op, std::size_t *at, std::size_t *count);
  ParticlesCall particles_adopt(std::uint64_t rid, const ParticlesAdopt &a, std::uint64_t frame);
  // The wire id of a RID argument as the hook log names it (a material, mesh or emitter).
  std::uint32_t material_id_of(std::uint64_t rid) const;
  std::uint32_t mesh_id_of(std::uint64_t rid) const;
  // canvas_item_add_particles at /12: {"op":"add_particles","particles","tex"}; an unknown RID
  // becomes `unsupported`/`unknown-particles`. Only when enabled.
  void add_particles(std::uint64_t item, std::uint64_t particles, std::uint64_t texture,
                     std::uint64_t frame);
  // The hook log's `state` lines: one per emitter whose version moved since its last note, taken
  // at each snapshot (with `state_notes`), stamped with the snapshot's frame. `entry` carries the
  // host's true counters (the drop-restart sabotage only skews the wire).
  struct ParticlesStateNote {
    std::uint64_t frame = 0;
    std::uint64_t rid = 0;  // 0 once freed
    rs2::ParticlesEntry entry;
  };
  std::vector<ParticlesStateNote> take_particles_states();
  // Particles shaders whose process material class is still unknown. Each pair identifies
  // the emitter's material and drawing item for the frame-boundary lookup through the node map.
  struct PpmCandidate {
    std::uint64_t shader_rid = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> pairs;  // (material RID, item RID)
  };
  std::vector<PpmCandidate> ppm_candidates() const;
  // LATE-CMBT: an emitter whose process material is `unknown-shader` (its material RID is known but
  // its shader RID, named by material_create_from_shader / material_set_shader, is not), drawn by
  // the item of each pair. rs_adopt.cpp resolves them at the frame boundary through the node map,
  // adopts a synthetic `particles` shader carrying the material's particle_process_material builtin
  // key, and re-keys the material to it.
  std::vector<std::pair<std::uint64_t, std::uint64_t>> ppm_unknown_candidates() const;
  // LATE-RES (gap #5): an emitter whose process material is `unknown-material` (its material RID is
  // not in the mirror at all -- a pre-arm ParticleProcessMaterial a post-arm emitter was given),
  // drawn by `item`. rs_adopt.cpp resolves them at the frame boundary through the node map: adopt
  // the material (adopt_ppm) and re-link the emitter's process material.
  struct PpmUnknownMaterialCandidate {
    std::uint64_t particles = 0;
    std::uint64_t material = 0;
    std::uint64_t item = 0;
  };
  std::vector<PpmUnknownMaterialCandidate> ppm_unknown_material_candidates() const;
  // The three candidate lists at once, for rs_adopt.cpp's frame-boundary resolve: the items'
  // AddParticles commands are walked at most once, and not at all when no emitter needs resolving.
  struct PpmResolveCandidates {
    std::vector<PpmCandidate> builtin;                                  // ppm_candidates()
    std::vector<std::pair<std::uint64_t, std::uint64_t>> unknown_shader;  // ppm_unknown_candidates()
    std::vector<PpmUnknownMaterialCandidate> unknown_material;  // ppm_unknown_material_candidates()
  };
  // Every live emitter's needs (a diagnostic, and the unit tests' oracle for the queue below).
  PpmResolveCandidates ppm_resolve_candidates() const;
  // a queue replaces the ppm epoch
  // and its walk of every emitter on most frames. Particle sessions enable it at start, or
  // before the adoption walk. An emitter is queued when its shader changes to particles mode,
  // on a process material set (particles_set_process_material, an adopted emitter), a shader binding of a
  // material (material_set_shader: every emitter on that material), and a draw of an emitter that
  // still needs work (canvas_item_add_particles, with the drawing item). take_ppm_candidates()
  // drains it into the three lists for the queued emitters only; it walks the items' commands once
  // (counted, ppm_scans()) only when a queued emitter that needs work came with no drawing item.
  // An emitter it cannot resolve is not retried by the drain: its next draw or binding re-queues
  // it. Off (the default, and after reset()) it records nothing.
  void set_ppm_queue(bool on);
  // Lock-free: whether anything was queued since the last take.
  bool has_pending_ppm() const { return ppm_queued_.load(std::memory_order_acquire); }
  PpmResolveCandidates take_ppm_candidates();
  std::uint64_t ppm_scans() const;
  void set_shader_particle_program(std::uint64_t shader_rid);
  void set_shader_ppm(std::uint64_t shader_rid, const rs2::BuiltinParticleProcessMaterial &key);

  // --- meshes (render-stream.md "Meshes") ------------
  //
  // The mesh table: its own per-session id counter (from 1, never reused), `version` 1 at
  // creation and + 1 per accepted mutating call -- exactly the hook log's counting
  // (rs_resource_log.h), which the checker compares (`mesh-versions-current`). Surfaces are whole
  // GRM1 payloads (shared, never copied again), so a snapshot pins the versions it names. Only
  // omit-op applies to the mesh taps (never omit-update: the hook log has no notion of it); the
  // omit-op names are the RenderingServer method names. A mesh tap naming a RID the table does
  // not know is counted (`mesh_unknown`) and changes nothing.
  //
  // mesh_create: a new id, ok, version 1, no surfaces, custom AABB zero.
  void mesh_create(std::uint64_t rid, std::uint64_t frame);
  // mesh_create_from_surfaces: a new id, version 1, every surface added; a refused one makes the
  // entry `unsupported` with its reason (its slot is kept so later indices line up).
  void mesh_create_from_surfaces(std::uint64_t rid, const std::vector<MeshSurfaceInput> &surfaces,
                                 std::uint64_t frame);
  // a mesh that already existed when the capture armed, read back
  // through mesh_get_surface at its first reference. Exactly mesh_create_from_surfaces plus its
  // custom AABB, with origin `adopted` and adopted_content `creation` (the dummy keeps the
  // creation-time surfaces; region updates it dropped are not recoverable). Never dropped.
  void mesh_adopt(std::uint64_t rid, const std::vector<MeshSurfaceInput> &surfaces,
                  const std::array<float, 6> &custom_aabb, std::uint64_t frame);
  // mesh_add_surface: appended, version + 1.
  void mesh_add_surface(std::uint64_t rid, const MeshSurfaceInput &surface, std::uint64_t frame);
  // One of the four mesh_surface_update_*_region taps (`op` its method name). `applied` is the
  // hook's verdict (D8: GLES3's bounds; a rejected or unknown update changes nothing). Applied:
  // version + 1 and, when `write` is non-null (an `ok` surface's bytes), the region is written
  // into the surface's payload; a null `write` (an already-refused surface, an omitted update) is
  // version + 1 only. The write lands in the mirror's own copy of the
  // GRM1 payload (copied first when a snapshot published it), the change is the memcmp of those
  // bytes, and the surface's hash and /11 body are dropped, to be rebuilt by the next snapshot
  // that reads them.
  void mesh_surface_update_region(std::uint64_t rid, const char *op, std::int32_t surface,
                                  bool applied, const MeshRegionWrite *write,
                                  std::uint64_t frame);
  // mesh_surface_remove: in range, the surface leaves and later ones renumber, version + 1.
  void mesh_surface_remove(std::uint64_t rid, std::int32_t surface, std::uint64_t frame);
  // mesh_clear: no surfaces, ok again, version + 1.
  void mesh_clear(std::uint64_t rid, std::uint64_t frame);
  // mesh_set_custom_aabb: position xyz, size xyz; version + 1.
  void mesh_set_custom_aabb(std::uint64_t rid, const std::array<float, 6> &aabb,
                            std::uint64_t frame);
  // canvas_item_add_mesh: the /4 add_mesh command (mesh id, transform, modulate, texture per
  // D11); a mesh RID the table does not know becomes an `unsupported` command with
  // `unknown-mesh`. Bumps content_version like every command.
  bool add_mesh(std::uint64_t item, std::uint64_t mesh, const rs2::Xform &transform,
                const rs2::Color4 &modulate, std::uint64_t texture, std::uint64_t frame,
                bool known_only = false);

  // --- shaders, materials, item and canvas material state
  //  ----------------------------------------------------------------------
  //
  // Two tables, each with its own per-session id counter (from 1, never reused) and `version` 1
  // at creation, + 1 per accepted mutating call -- the hook log's counting (rs_resource_log.h),
  // which the checker compares (`material-commands`). No tombstones (D5): freeing a shader sets
  // every material naming it to no shader (version + 1), freeing a material sets every item
  // naming it to `material: null`. Only omit-op applies to the shader and material taps (the hook
  // log has no omit-update); the item and canvas field taps are ordinary mutations (omit-op, then
  // omit-update). The omit-op names are the RenderingServer method names. A shader or material
  // tap naming a RID the table does not know changes nothing.
  //
  // GRC_SHADER_POLICY (D4), read at arm; survives until reset() (default Source). Params: every
  // non-builtin shader with code is `withheld` (hash and size kept, no payload anywhere). Exclude:
  // every non-builtin shader with code is `unsupported` / `shader-excluded`. A recognized
  // CanvasItemMaterial shader (D7) is engine content and travels as a payload under every policy.
  void set_shader_policy(rs2::ShaderPolicy policy);
  // perturb-shader sabotage (Q3c); 0 disables it. From `from_frame` on, every code the mirror
  // records for a non-builtin shader that contains the identifier `fragment` and ends (ignoring
  // whitespace) with `}` gets "\tCOLOR.rgb = vec3(1.0) - COLOR.rgb;\n" before that last `}` (a
  // new payload, re-hashed); the engine and the hook log keep the true code.
  void set_perturb_shader(std::uint64_t from_frame);
  // shader_create: a new id, ok, version 1, no code (mode, source and hash null).
  void shader_create(std::uint64_t rid, std::uint64_t frame);
  // shader_create_from_code: a new id, version 1, the code classified.
  void shader_create_from_code(std::uint64_t rid, const ShaderCodeInput &code, std::uint64_t frame);
  // shader_set_code: new payload and classification, version + 1.
  void shader_set_code(std::uint64_t rid, const ShaderCodeInput &code, std::uint64_t frame);
  // shader_set_default_texture_parameter: the (name, index) entry set to a known texture's id or
  // removed for RID(); an unknown texture RID removes it and marks the entry unresolvable (items
  // drawing with the shader then get `unsupported-material`). version + 1. A change in whether
  // defaults are resolvable also bumps and marks each bound material's version/status.
  void shader_set_default_texture_parameter(std::uint64_t rid, const std::string &name,
                                            std::uint64_t texture, std::int32_t index,
                                            std::uint64_t frame);
  // material_create: a new id, ok, version 1, shader null, no params.
  void material_create(std::uint64_t rid, std::uint64_t frame);
  // material_create_from_shader: a new id, version 1, shader set (an unknown non-null shader RID
  // leaves it null and makes the entry `unsupported` / `unknown-shader`).
  void material_create_from_shader(std::uint64_t rid, std::uint64_t shader, std::uint64_t frame);
  // material_set_shader: shader set (RID() -> null; unknown -> null + unknown-shader), version + 1.
  void material_set_shader(std::uint64_t rid, std::uint64_t shader, std::uint64_t frame);
  // material_set_param (D6, D8): NIL erases, OBJECT is rejected (no change, no version), a `rid`
  // names the texture table (RID() erases, as GLES3 then falls back to the default texture; an
  // unknown RID makes the entry `unknown-texture`), a param-type/param-range value makes the
  // entry `unsupported` until that name is set to a supported value or erased; version + 1 when
  // accepted.
  void material_set_param(std::uint64_t rid, const std::string &name, const DecodedParam &value,
                          std::uint64_t frame);
  // canvas_item_set_use_parent_material: the item field (D9).
  void set_use_parent_material(std::uint64_t item, bool enable, std::uint64_t frame);
  // --- render-stream/10 (CG1): the two conditional hooks ------
  // canvas_item_set_canvas_group_mode: mode 0 (disabled) clears the item's canvas_group, 1-3
  // replace it whole. A mode outside 0-3 changes nothing (the hook counts it). Item state, never
  // content_version; canvas_item_clear keeps it.
  void set_canvas_group_mode(std::uint64_t item, std::int32_t mode, float clear_margin,
                             bool fit_empty, float fit_margin, bool blur_mipmaps,
                             std::uint64_t frame);
  // canvas_item_set_copy_to_backbuffer: `enable` false clears it, true sets it with `rect` as the
  // engine received it (Rect2() is the whole target, the receiver's rule).
  void set_copy_to_backbuffer(std::uint64_t item, bool enable, const rs2::Rect4 &rect,
                              std::uint64_t frame);
  // --- render-stream/11 (UIT): conditional like PM1's ----
  // canvas_item_set_use_identity_transform: the item flag (renderer_canvas_cull.cpp:703-708). Item
  // state, never content_version; canvas_item_clear keeps it.
  void set_use_identity_transform(std::uint64_t item, bool enable, std::uint64_t frame);
  // canvas_item_set_instance_shader_parameter: instance_params[name] set (NIL kept as type nil,
  // OBJECT rejected, an unsupported type drops the name and adds the derived
  // `param-type` item entry until the name is set to a supported value).
  void set_instance_shader_parameter(std::uint64_t item, const std::string &name,
                                     const DecodedParam &value, std::uint64_t frame);
  // canvas_set_modulate: the canvas field (D10). An unknown canvas RID is the unknown-RID rule.
  void canvas_set_modulate(std::uint64_t canvas, const rs2::Color4 &color, std::uint64_t frame);
  // Version 3 point lights. All setters mirror engine fields without changing the forwarded call.
  void canvas_light_create(std::uint64_t rid, std::uint64_t frame);
  bool knows_created_light(std::uint64_t rid) const;
  void canvas_light_set_mode(std::uint64_t rid, int mode, std::uint64_t frame);
  void canvas_light_set_enabled(std::uint64_t rid, bool enabled, std::uint64_t frame);
  void canvas_light_set_texture_scale(std::uint64_t rid, float scale, std::uint64_t frame);
  void canvas_light_set_transform(std::uint64_t rid, const rs2::Xform &value, std::uint64_t frame);
  void canvas_light_set_texture(std::uint64_t rid, std::uint64_t texture, std::uint64_t frame);
  void canvas_light_set_texture_offset(std::uint64_t rid, float x, float y, std::uint64_t frame);
  void canvas_light_set_color(std::uint64_t rid, const rs2::Color4 &value, std::uint64_t frame);
  void canvas_light_set_height(std::uint64_t rid, float height, std::uint64_t frame);
  void canvas_light_set_energy(std::uint64_t rid, float energy, std::uint64_t frame);
  void canvas_light_set_z_range(std::uint64_t rid, int minimum, int maximum, std::uint64_t frame);
  void canvas_light_set_layer_range(std::uint64_t rid, int minimum, int maximum, std::uint64_t frame);
  void canvas_light_set_item_cull_mask(std::uint64_t rid, std::uint32_t mask, std::uint64_t frame);
  void canvas_light_set_blend_mode(std::uint64_t rid, int blend, std::uint64_t frame);
  void canvas_light_set_shadow_enabled(std::uint64_t rid, bool enabled, std::uint64_t frame);
  void canvas_item_set_light_mask(std::uint64_t rid, std::uint32_t mask, std::uint64_t frame);
  void adopted_light_mask(std::uint32_t mask);
  // Attachment of an unknown light is a sticky session-level report.
  void canvas_light_attach_to_canvas(std::uint64_t light, std::uint64_t canvas,
                                     std::uint64_t frame);

  // --- canvases on render-stream/6, calibrator 9 ---------------
  // viewport_attach_canvas (above) sets `attached` and resets the stacking to (0,0)
  // (rv.cpp:1265-1266); a canvas attached to the root viewport is supported (no extra-canvas).
  // viewport_remove_canvas: `attached = false`; the canvas and its items stay in the table.
  void viewport_remove_canvas(std::uint64_t viewport, std::uint64_t canvas, std::uint64_t frame);
  // viewport_set_canvas_stacking: the canvas's `layer` and `sublayer`.
  void viewport_set_canvas_stacking(std::uint64_t viewport, std::uint64_t canvas,
                                    std::int32_t layer, std::int32_t sublayer,
                                    std::uint64_t frame);
  // viewport_set_global_canvas_transform: the root's current global canvas transform. While it
  // differs bitwise from the session reference (set_global_canvas_reference) every snapshot
  // carries {op: viewport_set_global_canvas_transform, item: null, reason:
  // global-canvas-transform}.
  void viewport_set_global_canvas_transform(std::uint64_t viewport, const rs2::Xform &xform,
                                            std::uint64_t frame);
  // canvas_set_item_mirroring / canvas_set_item_repeat: sets the item's repeat, whose copies are
  // published in the lists of the item and those below it. An item refused them puts the
  // canvas-repeat entry, named after the op, in the snapshot for as long as that holds.
  void canvas_set_item_mirroring(std::uint64_t canvas, std::uint64_t item, float x, float y,
                                 std::uint64_t frame);
  void canvas_set_item_repeat(std::uint64_t item, float x, float y, std::int32_t times,
                              std::uint64_t frame);
  // canvas_set_parent: a non-null parent adds the sticky session-level canvas-follow-viewport
  // entry; RID() changes nothing.
  void canvas_set_parent(std::uint64_t canvas, std::uint64_t parent, std::uint64_t frame);
  // Arm-time declarations (Q3a): the stretch x global transform the global canvas transform is
  // compared with (the session's host_final_xform), and the root's snap_2d flags (D17; either
  // set -> every snapshot carries the session-level snap-2d entry). Both survive until reset().
  void set_global_canvas_reference(const rs2::Xform &xform);
  void set_snap_2d(bool transforms, bool vertices);

  // Canvas 2D (render-stream.md "Canvas 2D"). The host's switch, set once before arming; it
  // survives reset(). While on, every snapshot carries the root view, and the root view's snap
  // flags, not set_snap_2d's, decide the snap-2d entry.
  void set_canvas2d(int on);
  bool canvas2d() const;  // adoption reads a canvas texture's shading only under it
  // The root query's values at arm. A recorded root setter call wins over them.
  void set_root_view_start(std::uint32_t cull_mask, bool snap_transforms, bool snap_vertices);
  // The root view the next snapshot carries.
  rs2::RootView root_view();
  // The clear colour, read before each snapshot. A component that is not finite has no meaning to
  // the engine and is carried as 0; returns false when there was one.
  bool set_root_clear_color(rs2::Color4 color);
  // The root view's three setters, recorded per viewport whether or not the mirror streams, so
  // that the last call on the root wins over the root query. The records survive reset().
  void note_viewport_cull_mask(std::uint64_t viewport, std::uint32_t mask);
  void note_viewport_snap_transforms(std::uint64_t viewport, bool on);
  void note_viewport_snap_vertices(std::uint64_t viewport, bool on);
  // A freed viewport's records go with it, and a global shader parameter that holds a freed
  // texture stops being known. free_rid() and texture_replace() do this while the mirror streams;
  // the hooks call it for a RID that the engine frees in standby or through the lean table, where
  // the setters record too.
  void forget_freed_rid(std::uint64_t rid);
  // canvas2d: a global shader parameter call, applied to the table of globals whether or not the
  // mirror streams. The table outlives reset(), as the engine's globals outlive a session. The
  // next snapshot publishes it (publish_globals).
  void global_shader_call(const GlobalShaderRecord &record);
  // The loader's statement (rs_globals.h GlobalsTable::state_project).
  bool state_project_globals(const std::vector<GlobalsTable::Declaration> &declared);
  std::uint64_t global_shader_call_count();
  // The value shaders see, or nothing when the host does not know it.
  std::optional<GlobalWire> global_shader_value(const std::string &name);
  // canvas2d: publish_globals() on its own, for the frame callback to call before it reads the
  // epoch. snapshot() publishes too, so this changes only when the epoch moves.
  void service_globals();
  // Shaders judged again after globals or process material resolution, handed out once with
  // the shader's verdict as it is now. The caller holds the order of the mirror's and the log's
  // calls, so that the verdict is also the one of the log's entry.
  std::vector<GlobalShaderVerdict> take_global_shader_verdicts();
  // Apply the mirror's current verdict to the hook's copy of the code just given for rid.
  void judge_shader_copy(std::uint64_t rid, ShaderCopy *copy);
  // The RenderingServer textures that known sampler globals draw, for adoption.
  std::vector<std::uint64_t> global_sampler_textures();

  // canvas_item_set_default_texture_filter / _repeat: the item's own fields
  // (RenderingServer enums; an out-of-range value is ignored, as the server's
  // ERR_FAIL_INDEX does). They change the item entry, not content_version.
  void set_texture_filter(std::uint64_t item, std::int32_t filter, std::uint64_t frame);
  void set_texture_repeat(std::uint64_t item, std::int32_t repeat, std::uint64_t frame);

  // The root viewport's default texture filter and repeat, read at arm
  // through the Viewport binds, as RenderingServer
  // enums. Never `default` (the server refuses it).
  void set_texture_defaults(rs2::Filter filter, rs2::Repeat repeat);
  // viewport_set_default_canvas_item_texture_filter / _repeat: on the root
  // viewport, the transaction scalars; on any other viewport, the session-level
  // `non-root-viewport` entry (gate 0's rule), or with viewports live that viewport entry's
  // defaults. DEFAULT and out-of-range values are ignored, as renderer_viewport.cpp:1541-1554
  // refuses them.
  void viewport_set_texture_filter(std::uint64_t viewport, std::int32_t filter,
                                   std::uint64_t frame);
  void viewport_set_texture_repeat(std::uint64_t viewport, std::int32_t repeat,
                                   std::uint64_t frame);

  // texture_2d_create: a new id, kind image, version 1, status from the copy
  // (`bytes` is the GRT1 payload when copy.status is "ok", null otherwise).
  // G8kw (rs_texture_worker.h): with a `job`, an "ok" copy is a hook-time prediction whose hash
  // and bytes the job delivers; the entry is `ok` and pending until a snapshot settles it.
  void texture_2d_create(std::uint64_t rid, const PayloadCopy &copy, PayloadPtr bytes,
                         std::uint64_t frame, std::shared_ptr<TextureJob> job = nullptr);
  // a texture that already existed when the capture armed, met at
  // its first reference by a hooked call. Exactly texture_2d_create (a new id, kind image, version
  // 1, status from the copy, G8kw's job) but with origin `adopted` and `content` (Current or
  // Creation) as its adopted_content. Identity bookkeeping: no omit-op name, never dropped.
  RecoverInfo texture_adopt(std::uint64_t rid, const PayloadCopy &copy, PayloadPtr bytes,
                     rs2::AdoptedContent content, std::uint64_t frame,
                     std::shared_ptr<TextureJob> job = nullptr);
  // G8r: whether `rid` is in the texture / mesh table (a live entry, not a tombstone).
  bool knows_texture(std::uint64_t rid) const;
  bool knows_mesh(std::uint64_t rid) const;
  // LATE-RES (gap #5): whether `rid` names a live canvas item the mirror tracks.
  bool knows_item(std::uint64_t rid) const;
  // Whether `rid` is below a repeating source (not one itself): turning, scaling or skewing it
  // moves its copies, which a receiver replaying a tween cannot follow.
  bool repeated_below_source(std::uint64_t rid) const;
  std::uint32_t published_item_id(std::uint64_t rid) const {
    const auto *item = peek_item(rid);
    return item && item->published ? item->state.id : 0;
  }

  stills::Ids static_texture_ids(const stills::Binding &) const;
  bool flipbook_target(std::uint64_t rid, flipbooks::Target *target) const;
  std::uint32_t flipbook_texture_id(std::uint64_t rid) const;
  static flipbooks::Image flipbook_image(const PayloadCopy &, PayloadPtr, std::int32_t width,
                                         std::int32_t height, std::uint64_t version, bool pending);

  // Read hook values without marking resource tables dirty. Opt in to unpublished entries
  // only for API validation; Material::published still gates snapshot association.
  std::optional<tweens::Material> tween_material(std::uint64_t rid, bool unpublished = false) const;

  // --- pre-arm shaders and materials, adopted with origin
  // `adopted` through the same tables. Identity bookkeeping: no omit-op name, never dropped.
  // shader_adopt: exactly shader_create_from_code (the code the capture recovered: a temporary
  // Shader's preprocessed code, or a CanvasItemMaterial template), origin adopted.
  void shader_adopt(std::uint64_t rid, const ShaderCodeInput &code, std::uint64_t frame);
  // shader_adopt_refused: a shader that exists but whose code cannot be recovered (Q5's
  // shader-adopt-include): no code, `unsupported` with `reason`, origin adopted.
  void shader_adopt_refused(std::uint64_t rid, rs2::ShaderReason reason, std::uint64_t frame);
  // material_adopt: exactly material_create, origin adopted (its shader and parameters then arrive
  // through material_set_shader / material_set_param, as the hooks would have declared them).
  void material_adopt(std::uint64_t rid, std::uint64_t frame);
  bool knows_shader(std::uint64_t rid) const;
  bool knows_material(std::uint64_t rid) const;
  // The code of a known shader's GRP1 payload (false when it has none).
  bool shader_code_of(std::uint64_t rid, std::string *code) const;
  // Re-keys a shader entry from `old_rid` to `new_rid` (G8m: a CanvasItemMaterial template shader
  // adopted before its engine RID was known, D12), keeping its id; nothing when `new_rid` is known.
  void shader_rebind(std::uint64_t old_rid, std::uint64_t new_rid);
  // The references the mirror could not resolve (rs_adopt.cpp resolves them at the next frame
  // boundary): items whose last canvas_item_set_material named an unknown material, and
  // materials whose last shader named an unknown shader, each with the items that draw with it
  // as their own material.
  //
  // a pending queue replaces the adoption epoch and its scan of
  // every material and item. While it is on (adoption's arm turns it on), the three calls that can
  // leave such a reference -- set_material naming an unknown material or giving an item a material
  // whose shader is unknown, material_create_from_shader and material_set_shader naming an unknown
  // shader -- append it. take_pending_material_refs() drains the queue, dropping duplicates and
  // entries a later call made stale, and finds the holders of a material whose queued entries named
  // no item (one pass over the items, only then). Off (the default, and after reset()) it records
  // nothing.
  struct PendingMaterialRefs {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> items;  // (item RID, material RID)
    struct MaterialRef {
      std::uint64_t material = 0;
      std::uint64_t shader = 0;
      std::vector<std::uint64_t> items;  // item RIDs whose own material it is
    };
    std::vector<MaterialRef> materials;
  };
  void set_material_refs_queue(bool on);
  // Lock-free: whether anything was queued since the last take.
  bool has_pending_material_refs() const {
    return material_refs_queued_.load(std::memory_order_acquire);
  }
  PendingMaterialRefs take_pending_material_refs();
  // The scans take_pending_material_refs() made over the items (LAR6's resolve-queue-only reads it).
  std::uint64_t material_refs_scans() const;
  // item ids are dense and never reused, so the ids
  // from a watermark to next_item_id() - 1 are the items created since; item_info() reads one
  // (false once it is gone: freed, or re-keyed away) without marking it.
  std::uint32_t next_item_id() const { return next_item_id_; }
  bool item_info(std::uint32_t id, std::uint64_t *rid, bool *published) const {
    const Item *item = items_.find(id);
    if (item == nullptr) {
      return false;
    }
    *rid = item->rid;
    *published = item->published;
    return true;
  }
  // texture_2d_placeholder_create: a new id, kind placeholder, version 1.
  void texture_2d_placeholder_create(std::uint64_t rid, std::uint64_t frame);
  // VS2: a pre-arm placeholder a proxy names (AnimatedTexture's, whose re-point runs only in
  // frame_pre_draw, never on a headless host), adopted as a placeholder: origin adopted,
  // adopted_content current (no bytes to distrust). Live only; a known RID is left alone.
  void adopt_placeholder(std::uint64_t rid, std::uint64_t frame);
  // texture_2d_update: a known id gets version + 1 and, when the layer is 0 and
  // the shape equals the texture's, the new payload; otherwise it becomes
  // `unsupported` (`layered-update`, `update-shape-mismatch`). An unknown RID is
  // counted (texture_update_unknown) and changes nothing.
  void texture_2d_update(std::uint64_t rid, const PayloadCopy &copy, PayloadPtr bytes, int layer,
                         std::uint64_t frame, std::shared_ptr<TextureJob> job = nullptr);
  // texture_replace(t, b): t takes b's kind, status, reason and payload at
  // version + 1, and b's id leaves the table (the storage frees b itself, with
  // no free call). b unknown: t becomes `unsupported` (`unknown-texture`). t
  // unknown: b's id leaves the table. t == b: nothing.
  void texture_replace(std::uint64_t texture, std::uint64_t by_texture, std::uint64_t frame);
  // Size override: the texture's logical
  // size. A change of the size the entry would carry (set only when it differs from the payload's)
  // moves the version when `bump`; adoption passes false for the size a pre-arm texture already
  // had. Outside 1..16384 (GLES3 refuses it) or an unknown RID: nothing.
  void texture_set_size_override(std::uint64_t rid, std::int32_t width, std::int32_t height,
                                 std::uint64_t frame, bool bump = true);
  // Set once before arming (survives reset()): whether texture_set_size_override applies.

  // --- render-stream.md "Resource hint and unhint records": the `create` source --------------------------------
  //
  // While the watch is on (a /15 host; reset() keeps the setting and forgets the watched ids),
  // every image texture created while armed is watched until its payload is at rest (its worker
  // done, or a synchronous copy); poll_hint_sources() then hands it over once, with the entry an
  // `ok` snapshot would carry for it and the bodies already held (no copy, decode or hash). A
  // texture whose content changed, failed or left the table first is dropped from the watch.
  void set_hint_watch(bool on);
  struct HintSource {
    std::uint64_t rid = 0;
    rs2::TextureEntry entry;
    PayloadPtr body;
    std::vector<std::pair<std::string, PayloadPtr>> variant_bodies;
    GeneratedHold hold;  // hint_hold()
  };
  void poll_hint_sources(std::vector<HintSource> *out);
  // The ASTC variants that may still come for an image (rs_hints.h Entry::hold), none open when none
  // will. `copy` is a settled image outside the table, such as one the warm pass prepared.
  GeneratedHold hint_hold(const PayloadCopy &copy) const;
  // Whether a hint for `hash`, made at the texture's `version` with `hold`, is out of date on an ASTC host:
  // one of its held variants settled, or the texture has another version of the same content, which can be
  // eligible where the earlier one was not. Fills `out` as poll_hint_sources().
  // A RID outside the table answers from its warm image.
  bool hint_moved(std::uint64_t rid, const std::string &hash, std::uint64_t version,
                  const GeneratedHold &hold, HintSource *out) const;
  // A hinted image the scene does not name yet, so not in the table. On a live-only ASTC host it is
  // encoded after every waiting scene texture, and its result serves the hint and any texture that
  // later has the same content. Kept until the hint leaves (forget), the watch or the encoder ends.
  void add_warm_image(const PayloadCopy &copy, PayloadPtr bytes);
  void forget_warm_image(const std::string &hash);
  // The content hash of `rid`'s texture now: 0 unknown RID; 1 an `ok` image (`hash` empty while a
  // newer worker is still running); 2 known but not an ok image.
  int texture_hash(std::uint64_t rid, std::string *hash) const;
  // The entry an `ok` image texture with this (settled) copy carries, and its variants' bodies
  // (the `warm` source: a pre-arm texture the warm pass prepared).
  static rs2::TextureEntry ok_image_entry(const PayloadCopy &copy,
                                          std::vector<std::pair<std::string, PayloadPtr>> *bodies);
  // Registers an unknown target with a known by-texture's content, as adopted; other cases change
  // nothing. `image_only`, for a target that was never refused, also requires an `ok` image
  // by-texture and a target that is not null, a canvas or a viewport.
  bool texture_replace_recover(std::uint64_t texture, std::uint64_t by_texture,
                               std::uint64_t frame, RecoverInfo *out, bool image_only = false);

  // spurious-texture-update sabotage: bumps the version of
  // the lowest-id `ok` image and re-copies its identical bytes. Returns that
  // texture's RID (0 when there is none) so the caller can write the matching
  // hook-log line.
  std::uint64_t spurious_texture_update(std::uint64_t frame);

  // --- canvas textures  ---
  //
  // canvas_texture_create: a new id, kind canvas, status ok, version 1,
  // {diffuse: null, filter: default, repeat: default} (identity tap: only
  // omit-op applies).
  void canvas_texture_create(std::uint64_t rid, std::uint64_t frame);
  // PM9 (late-arm canvas texture adoption): a canvas texture that existed before arm, adopted from
  // the CanvasTexture resource's getters (rs_adopt.cpp adopt_canvas_texture_ref), as
  // canvas_texture_create + set_channel + set_filter + set_repeat would have declared it: origin
  // `adopted`, one entry. `diffuse`/`normal`/`specular` are RIDs the mirror must already know (an
  // unknown diffuse is the entry's unknown-texture reason; a non-null normal/specular is the
  // canvas-texture-channel reason).
  void canvas_texture_adopt(std::uint64_t rid, std::uint64_t diffuse, std::uint64_t normal,
                            std::uint64_t specular, std::int32_t filter, std::int32_t repeat,
                            std::uint64_t frame, const CanvasShading &shading = {});
  // canvas_texture_set_channel: channel 0 (DIFFUSE) sets/clears `diffuse` to the
  // wire id of a known RID, null for RID(), or an unresolvable non-null RID
  // (reason unknown-texture, D10). Channel 1 (NORMAL) or 2 (SPECULAR) only ever
  // records whether it is non-null: set makes the entry `unsupported`
  // (canvas-texture-channel); clearing both back to null makes it `ok` again.
  // Any other channel value is ignored, as the server's ERR_FAIL_INDEX is.
  // version + 1 only when something actually changed.
  void canvas_texture_set_channel(std::uint64_t canvas_texture, std::int32_t channel,
                                  std::uint64_t texture, std::uint64_t frame);
  // canvas_texture_set_shading_parameters, carried under canvas2d only: the specular red, green,
  // blue and the shininess (Godot puts the shininess where the colour's alpha was). A number that
  // is not finite is carried as 0 and logged once. version + 1 only on an actual change.
  //
  // Under canvas2d the normal and specular channels are kept by RID, and each snapshot resolves
  // them to texture ids: null while the RID names nothing that can be delivered, with the
  // session-level `canvas-texture-channel` entry, and null without it once the RID is freed.
  void canvas_texture_set_shading(std::uint64_t canvas_texture, const rs2::Color4 &color,
                                  float shininess, std::uint64_t frame);
  // canvas_texture_set_texture_filter / _repeat: the canvas texture's own
  // filter/repeat (RenderingServer enums; out of range is ignored). version + 1
  // only on an actual change.
  void canvas_texture_set_filter(std::uint64_t canvas_texture, std::int32_t filter,
                                 std::uint64_t frame);
  void canvas_texture_set_repeat(std::uint64_t canvas_texture, std::int32_t repeat,
                                 std::uint64_t frame);

  // True when the omit-op sabotage drops `op` at `frame` (the hooks also leave
  // such a texture call out of the hook log's registry; rs_resource_log.h).
  bool omits(const char *op, std::uint64_t frame) const;

  // --- viewport surfaces (VS2; render-stream.md "Non-root viewports") ---------
  //
  // Live exactly when the session speaks /16 and the 20 viewport hooks are planned
  // (set_viewports(true), before arming; survives reset()). Not live, every tap below
  // is a no-op and the generalized root-only handlers (viewport_attach_canvas, ...) keep typing a
  // non-root viewport `non-root-viewport`, so a snapshot carries nothing new. Live, the mirror
  // keeps a viewport table (ids from 1, never reused; reset() restarts them) with Godot's
  // RendererViewport defaults (update when_visible, clear always, 0x0, inactive, no parent,
  // opaque, cull mask 0xFFFFFFFF, filter linear, repeat disabled), one `viewport` texture per
  // viewport (shared texture counter), and `proxy` textures. Calls naming the root viewport are
  // ignored by the new taps; a call naming an unknown non-root viewport is the unknown-RID rule
  // (pre-existing-object, or counted under Skip) and counted in unknown_viewport_calls. Creates
  // (viewport_create, texture_proxy_create) are identity taps (omit-op only), the rest mutations.
  void set_viewports(bool live);        // survives reset()
  bool viewports_live() const;
  void viewport_create(std::uint64_t rid, std::uint64_t frame);   // new entry (origin created) + its `viewport` texture
  void viewport_get_texture(std::uint64_t viewport, std::uint64_t rt, std::uint64_t frame); // rt!=0: rt -> that viewport (rendered host)
  void viewport_set_size(std::uint64_t vp, std::int32_t w, std::int32_t h, std::uint64_t frame);
  void viewport_set_active(std::uint64_t vp, bool active, std::uint64_t frame);  // false->true: active_seq = ++counter
  void viewport_set_parent_viewport(std::uint64_t vp, std::uint64_t parent, std::uint64_t frame); // root rid -> 0, RID() -> null
  void viewport_set_canvas_cull_mask(std::uint64_t vp, std::uint32_t mask, std::uint64_t frame);
  void viewport_set_update_mode(std::uint64_t vp, std::int32_t mode, std::uint64_t frame); // once: ++once_seq every call
  void viewport_set_clear_mode(std::uint64_t vp, std::int32_t mode, std::uint64_t frame);  // next_frame: ++clear_seq every call
  void viewport_set_disable_3d(std::uint64_t vp, bool on, std::uint64_t frame);
  void viewport_set_disable_2d(std::uint64_t vp, bool on, std::uint64_t frame);
  void viewport_attach_camera(std::uint64_t vp, std::uint64_t camera, std::uint64_t frame);
  void viewport_set_scenario(std::uint64_t vp, std::uint64_t scenario, std::uint64_t frame);
  void viewport_set_transparent_background(std::uint64_t vp, bool on, std::uint64_t frame);
  void viewport_set_use_hdr_2d(std::uint64_t vp, bool on, std::uint64_t frame);   // true: session viewport-hdr-2d
  void viewport_set_snap_2d_transforms(std::uint64_t vp, bool on, std::uint64_t frame);
  void viewport_set_snap_2d_vertices(std::uint64_t vp, bool on, std::uint64_t frame);
  void viewport_set_msaa_2d(std::uint64_t vp, std::int32_t msaa, std::uint64_t frame); // !=0: session viewport-msaa-2d
  void instance_set_scenario(std::uint64_t instance, std::uint64_t scenario, std::uint64_t frame);
  // Proxy resolution (create, update, adopt): `adjacent_viewport` (adopt: `viewport`) a known
  // viewport -> its viewport texture; else `base` a render-target RID viewport_get_texture
  // reported -> that viewport's texture; else `base` a known non-proxy texture -> it; else
  // `proxy-unresolved` (a base naming a proxy is unresolved: Godot refuses proxy-of-proxy).
  // Re-pointing to another target (or between ok and unresolved) raises `version`.
  void texture_proxy_create(std::uint64_t proxy, std::uint64_t base, std::uint64_t adjacent_viewport, std::uint64_t frame);
  void texture_proxy_update(std::uint64_t proxy, std::uint64_t base, std::uint64_t adjacent_viewport, std::uint64_t frame);
  // Node route (main thread; the caller does the engine reads outside the lock):
  // item: a canvas item RID whose command or instance parameter names it; 0 when the consumer is
  // a material parameter or a canvas texture's diffuse (no node to search, the registry route only).
  struct UnresolvedProxyUse { std::uint64_t proxy = 0; std::uint64_t item = 0; };
  // Takes the queued consumer events of unresolved proxies not yet tried, one per proxy, in texture
  // id order: a command / parameter / diffuse naming one as it is recorded, or a re-point into
  // unresolved while consumers exist (found once, at the re-point). O(queued): never walks items.
  std::vector<UnresolvedProxyUse> unresolved_proxy_uses();
  // The uses among `uses` whose proxy is still unresolved and untried (after a re-resolution).
  std::vector<UnresolvedProxyUse> still_unresolved(std::vector<UnresolvedProxyUse> uses) const;
  void proxy_node_route_result(std::uint64_t proxy, std::uint64_t viewport, std::uint64_t frame); // viewport 0: not found (stays proxy-unresolved, counted once)
  // Adoption (arm walk / materialize); origin adopted, adopted_content current:
  struct AdoptedViewport {
    std::uint64_t rid = 0, parent = 0;   // parent: enclosing viewport RID (root rid -> 0 on the wire)
    bool active = false; std::int32_t width = 0, height = 0; bool transparent = false;
    std::int32_t update_mode = 2, clear_mode = 0; bool disable_2d = false, disable_3d = false;
    bool renders_3d = false; bool hdr_2d = false; std::int32_t msaa_2d = 0; std::uint32_t canvas_cull_mask = 0xFFFFFFFFu;
    std::int32_t default_filter = 1, default_repeat = 1; bool snap_transforms = false, snap_vertices = false;
    rs2::Xform global_xform = rs2::kIdentityXform;
    std::uint64_t default_proxy = 0;     // get_texture().get_rid(): adopted as an ok proxy of this viewport's texture
    // D9: the World3D scenario RID the viewport renders (0: unknown) and whether it has a current
    // Camera3D. With a scenario, renders_3d follows the mirror's per-scenario instance membership
    // (seeded at the arm, seed_scenario_instances) exactly as a born viewport's does; without one,
    // `renders_3d` stands in for the world until viewport_set_scenario names it.
    std::uint64_t scenario = 0;
    bool has_camera = false;
  };
  void adopt_viewport(const AdoptedViewport &v, std::uint64_t frame);  // active_seq in call order (tree order); once -> once_seq 1
  // D9 (late equals born): the hooks' instance -> scenario membership from before the arm (kept
  // since load, standby included), merged into the mirror's at the arm, before the adoption walk.
  // An instance the mirror already places is left as it is (its own tap is newer).
  void seed_scenario_instances(const std::vector<std::pair<std::uint64_t, std::uint64_t>> &members,
                               std::uint64_t frame);
  void adopt_proxy(std::uint64_t proxy, std::uint64_t base, std::uint64_t viewport, std::uint64_t frame); // same resolution as create

  // --- publication -----------------------------------------------------------

  // A complete copy of the current state, ordered as render-stream.md "Transaction record" requires:
  // session-level `unsupported` entries first (degenerate-host-size, then the
  // others in first-observed order), then item-level entries (unsupported-op
  // per distinct command name, unsupported-state for a material, and
  // draw-index-tie) by item id, then op
  // (byte order). `seq` and `frame` are copied into the snapshot.
  //
  // Since G2b2 the copy also holds the texture table (sorted by id; a `freed`
  // tombstone that no command names any more leaves the table here, at the
  // first snapshot in which nothing names it), the derived item-level
  // `unknown-texture` / `unsupported-texture` entries (render-stream.md "Unsupported operations"), the root's default filter and repeat,
  // and the payload of every `ok` image entry. Since G5e it also holds the mesh
  // table (sorted by id; a `freed` tombstone leaves at the first snapshot in
  // which no add_mesh names it), the derived `unsupported-mesh` entries, and
  // every `ok` mesh's surface payloads (Captured::payloads holds both kinds).
  // Reserve while snapshot still holds the mirror lock. Hooks may allocate IDs
  // after it returns, so projection must draw its IDs from these earlier ranges.
  class OnceIds {
   public:
    explicit OnceIds(OnceHold::IdCounts counts) : counts_(counts) {}
    OnceIds(const OnceIds &) = delete;
    OnceIds &operator=(const OnceIds &) = delete;
    ~OnceIds() { finish(); }
    std::uint32_t allocate(OnceTable table);
    void finish();
   private:
    friend class Mirror;
    void reserve(Mirror &mirror);
    Mirror *mirror_ = nullptr;
    OnceHold::IdCounts counts_, next_{}, end_{};
  };
  Captured snapshot(std::uint64_t seq, std::uint64_t frame, bool retain_once_pending = false,
                    bool private_once = false, OnceIds *once_ids = nullptr);
  bool once_viewports_tracked() const { return once_viewports_tracked_.load(std::memory_order_relaxed); }
  std::vector<rs2::ViewportEntry> once_viewports();
  std::uint32_t allocate_once_id(OnceTable table);
  void once_inputs(const std::set<std::uint32_t> &particles, bool reads_time);
  void once_changed();

  // --- lazy Basis variants (rs_texture_delivery.h) --
  //
  // `submit` queues an encode (rs_texture_basis.h submit_basis_job); null (the default, and every
  // stream but basis-uastc and astc ones) means no encode is ever started. Survives reset().
  using BasisSubmit = std::function<bool(const BasisJobPtr &)>;
  // `can_prepare`: a job may produce a variant (false for a lookup without a cache). `running`: whether
  // a refused submit can succeed later; null means it always can.
  void set_basis_submit(BasisSubmit submit, bool live_only = false, bool can_prepare = true,
                        std::function<bool()> running = nullptr);
  // Each generated variant of a texture (GeneratedKind) has its own demand, job and outcome below.
  // Revokes obsolete live work immediately. Reactivation and publication wait for service_basis().
  void update_live_basis_demand(BasisDemand demand);
  // Runs before the snapshot. Live-only mode applies the accepted hellos to a bounded queue
  // and attaches completed variants without waiting. The eager path starts work on every
  // eligible image. It can hold completed variants (`attach` false) or wait for every job
  // (`wait` true) for the fixed-frame fixture. Returns the number of current variants attached.
  std::size_t service_basis(bool attach, bool wait);
  struct LiveBasisStats {
    std::int64_t skipped = 0;
    std::int64_t reactivated = 0;
    std::int64_t abandoned = 0;
    // Names in `pending` keys: published, then cleared by a variant (settled) or without one.
    std::int64_t pending_published = 0;
    std::int64_t pending_settled = 0;
    std::int64_t pending_fallback = 0;
  };
  LiveBasisStats live_basis_stats() const;
  // The current image outcome for a prepare request, read after service_basis on the main thread.
  // Pending until every variant of the image has one, then the least complete of them.
  BasisResult basis_prepare_result(std::uint64_t rid) const;
  // Read-only: never settle a publication job to validate a preview. A version-zero hint
  // binds its current version through the output token before the producer submits it.
  bool preview_current(std::uint32_t id, std::uint64_t rid, std::uint64_t version,
                       const std::string &hash, std::uint64_t *current_version = nullptr) const;
  // G8kf: GRC_TEXTURE_PENDING=publish (see TextureWorkerConfig). The frame callback calls
  // service_pending() before it reads the epoch: a texture published as `delivery-pending` whose
  // worker has finished gets its next version, which advances the epoch (a mutation).
  void set_publish_pending(bool on);
  void service_pending();
  std::uint64_t pending_published() const;
  // Every unfinished encode job (stream end: entry.cpp abandons them after the pool dropped them).
  std::vector<BasisJobPtr> basis_jobs() const;

  // Unknown-texture diagnostic notes are bounded and live only in this mirror's arm.
  // During staged adoption, retain every pending command dependency until it resolves.
  void set_recover(bool notes_on, bool republish, bool commands = false);
  // Queued readbacks are scheduling dependencies, separate from bounded refusal diagnostics.
  // A failed readback transfers its material/item notes to the refusal index.
  void texture_stage_pending(std::uint64_t rid);
  void texture_stage_finished(std::uint64_t rid);
  RefusalDependents recover_dependents(std::uint64_t rid, std::size_t cap) const;
  RecoverIndexReport recover_report(std::size_t cap) const;
  MirrorStats stats() const;
  // Tests: the bytes kept only to be reused, counted from the storage itself. At most 512 KiB.
  std::size_t retained_storage_bytes() const;
  // TDR served-at-rest: every texture body the mirror holds (bytes, block variants, finished
  // jobs' bodies), each distinct body once across `seen`.
  void at_rest_census(RestCensus *out, std::unordered_set<const void *> *seen) const;
  // Borrows the source-format body; the caller inflates and calls the engine after unlocking.
  bool texture_source_body(std::uint64_t rid, int format, PayloadPtr *out) const;

  // The shadow oracle ( GRC_HC_SHADOW=1, a
  // test knob, never the product default): every snapshot is also built by the full walk the
  // persistent tables replaced, and the two must agree entry by entry (items, canvases, the
  // item-level unsupported entries, the multimesh and particles tables' item references and
  // flags), and so must make_patch(previous, this)'s encoded bytes at `version` (the stream's).
  // The first difference is kept (hc_shadow_failure: "<table> id <id>: <what>"); the caller ends
  // the stream with it.
  void set_hc_shadow(bool on);
  std::string hc_shadow_failure() const;
  bool hc_shadow_enabled() const;
  // The HC4a sabotage this mirror runs ("hc-skip-dirty", "hc-stale-derived"; empty: none).
  std::string hc_sabotage() const;
  // Tests: every Mirror constructed after this starts with the shadow oracle on (at V6), and the
  // number of mismatches every Mirror has found so far.
  static void set_default_hc_shadow(bool on);
  static std::uint64_t hc_shadow_mismatches_total();
  // Tests and the shadow oracle: recounts every resource reference from the tables and compares it
  // with the maintained counts. Empty when they agree, else the first difference.
  std::string reference_count_difference() const;
  // HC4a sabotages (env GRC_HC_SABOTAGE, never on the wire): `skip_dirty` drops every 16th dirty
  // mark (the item's change waits for its next mark); `stale_derived` skips one item's
  // item-level unsupported recompute (the first that would change its entries).
  void set_hc_sabotage(bool skip_dirty, bool stale_derived);
  // HC4b sabotage `hc-skip-dirty-texture` (env GRC_HC_SABOTAGE, never on the wire): the first
  // texture marked after a snapshot published it loses that mark and every later one, so its
  // published entry, payload and names stay what they were.
  void set_hc_sabotage_texture(bool skip_dirty_texture);
  // HC4b: the inline threshold (GRC_RESOURCE_INLINE_MAX_BYTES) the snapshots' name index counts
  // |inline(state)| at (Captured::inline_count). Set before arming.
  void set_inline_max(std::uint64_t inline_max_bytes);

 private:
  // What a repeated item publishes (rs_mirror_repeat.h): the list and its digest, and what they
  // were made from.
  struct RepeatPublished {
    std::uint64_t counter = 0;  // the item's command counter
    repeat::Plan plan;
    repeat::Widened result = repeat::Widened::Unchanged;
    rs2::SharedVector<rs2::Command> commands;  // the recorded list itself unless Widened
    std::uint64_t digest = 0;
  };
  struct Item {
    rs2::ItemState state;
    std::uint64_t rid = 0;
    // HC4a: in its table's dirty set (ItemMap::mut); cleared by the snapshot that visits it.
    bool dirty = false;
    std::uint64_t command_generation = 0;
    // W11b: the stable content_version (V11Options) and the mirror counter it was computed at.
    bool cv_digest_set = false;
    std::uint64_t cv_digest_of = 0;
    std::uint64_t cv_digest = 0;
    // HC2: the command list cv_digest describes (the one last published), shared with the
    // snapshots; a re-record equal to it publishes it again instead of its own copy.
    rs2::SharedVector<rs2::Command> cv_commands;
    // G55d (render-stream.md "Canvases and items"): the last canvas_item_set_material named a non-null RID
    // the material table does not know -- `material: null` plus the derived `unknown-material`.
    bool unknown_material = false;
    std::uint64_t unknown_material_rid = 0;  // G8m: that RID (0 when none)
    // G55d: instance parameters (sorted by name on publication) and the names whose last value
    // had an unsupported type (the derived `param-type` entry while non-empty).
    std::map<std::string, rs2::Param> instance_params;
    std::map<std::string, std::uint64_t> instance_param_unsupported;  // pending texture RID, or 0
    // Non-null skeleton (calibrator 7): same idea, its own op name.
    bool unsupported_skeleton = false;
    std::uint64_t skeleton_rid = 0;
    // Skip policy only: the unknown RID this item was parented to (state.parent is then None and
    // the item is in no child list); 0 otherwise.
    std::uint64_t unknown_parent = 0;
    // Emitted by at least one snapshot (decides whether entering a withheld subtree re-keys it).
    bool published = false;
    // canvas_set_item_repeat / canvas_set_item_mirroring (the last call wins).
    repeat::Own repeat;
    bool repeat_mirroring = false;
    bool repeated = false;  // an own repeat, or an ancestor's
    std::unique_ptr<RepeatPublished> repeat_published;  // while `repeated`, once published
  };
  struct Canvas {
    rs2::CanvasState state;
    std::uint64_t rid = 0;
  };
  struct LightRec {
    rs2::PointLightEntry entry;
    std::uint64_t texture_rid = 0;
    bool enabled = true;
    bool directional = false;
    bool shadow = false;
  };
  struct CanvasLightSets {
    std::vector<std::uint64_t> points;
    std::vector<std::uint64_t> directional;
  };
  LightRec *light_for(std::uint64_t rid, const char *op, std::uint64_t frame);
  void light_attach(LightRec &light, std::uint64_t rid, std::uint32_t canvas);
  void light_reports(const LightRec &light);
  void light_viewport_attach(std::uint64_t viewport, std::uint32_t canvas);
  void light_viewport_remove(std::uint64_t viewport, std::uint32_t canvas);
  void light_canvas_free(std::uint32_t canvas);
  bool light_free(std::uint64_t rid);
  void publish_lights(rs2::Snapshot &out, Captured *once = nullptr, OnceIncomplete *incomplete = nullptr);
  void light_texture_ref(LightRec &light, std::uint32_t id);
  bool light_texture_pending(std::uint64_t rid) const;

  // A texture's variant waiting for a job slot.
  struct Deferred {
    std::uint32_t id;
    GeneratedKind kind;
  };
  // One generated variant of a texture's current content.
  struct Generated {
    bool skipped_for_demand = false;
    BasisJobPtr job;  // the encode while it runs
    std::optional<std::list<Deferred>::iterator> deferred;
    GeneratedVariant made;  // once attached, with its bodies
    PayloadPtr bytes;
    PayloadPtr opacity;
    BasisResult result = BasisResult::Pending;
    bool pending = false;  // the entry's `pending` key names it (announce_astc)
  };
  struct Texture {
    std::uint32_t id = 0;
    bool hc_dirty = false;  // HC4b: in its table's dirty set (ResMap::mark)
    std::uint64_t rid = 0;  // 0 once freed (a tombstone) or retired
    rs2::TextureKind kind = rs2::TextureKind::Image;
    rs2::TextureStatus status = rs2::TextureStatus::Ok;
    bool has_reason = false;
    rs2::TextureReason reason = rs2::TextureReason::UnsupportedFormat;
    std::uint64_t version = 1;
    // G8r: `adopted` for a texture the capture met already
    // existing at arm; its adopted_content (None exactly when origin is Created).
    rs2::Origin origin = rs2::Origin::Created;
    rs2::AdoptedContent adopted_content = rs2::AdoptedContent::None;
    // The last accepted copy's description (kind image): its shape decides
    // whether an update is accepted, as in the hook log.
    PayloadCopy copy;
    PayloadPtr bytes;  // the payload while status is ok and kind image
    // G8kw: the worker delivering `copy.hash` and `bytes` (null once settled, or when synchronous).
    std::shared_ptr<TextureJob> job;
    // G8kf (render-stream.md "Textures and variants"): `published_ok` once a snapshot carried this
    // texture as an `ok` entry; `pending_version` the version a snapshot carried it at as
    // `delivery-pending` (0: none). The entry returns as `ok` at the next version.
    bool published_ok = false;
    std::uint64_t pending_version = 0;
    // G8ku (D6, D12): `updated` once a texture_2d_update reached it (D12(a): never Basis after),
    // and what became of each generated variant of the current content.
    bool updated = false;
    PerKind<Generated> generated;
    // The demand of snapshots that carry this content's unfinished copy: resolving one can
    // publish a pending name before this table has it.
    BasisDemand astc_held;
    // Canvas fields (kind == Canvas only).
    bool has_diffuse = false;
    std::uint32_t diffuse_id = 0;
    // A non-null diffuse RID the mirror never saw created (unknown-texture);
    // `has_diffuse` is false in that case too (nothing to name on the wire), and once freed.
    bool diffuse_unknown = false;
    std::uint64_t pending_diffuse_rid = 0;  // guards staged recovery against a newer binding
    bool normal_set = false;    // a non-null normal channel is set
    bool specular_set = false;  // a non-null specular channel is set
    rs2::Filter filter = rs2::Filter::Default;
    rs2::Repeat repeat = rs2::Repeat::Default;
    // canvas2d: the normal and specular channels by RID (0 once freed), the ids the last snapshot
    // resolved them to (0: null) and the shading. `maps_set`: a channel call has moved the version
    // since the last resolution, which therefore does not move it again.
    std::uint64_t normal_rid = 0;
    std::uint64_t specular_rid = 0;
    std::uint32_t normal_id = 0;
    std::uint32_t specular_id = 0;
    std::array<float, 4> shading = {1.0f, 1.0f, 1.0f, 1.0f};
    bool maps_set = false;
    // render-stream.md "Textures and variants": texture_set_size_override's logical size (0 x 0: none).
    // Kept across texture_2d_update; texture_replace takes the source's (GLES3 copies the struct).
    std::uint16_t override_w = 0;
    std::uint16_t override_h = 0;
    // VS2 (render-stream.md "Non-root viewports"): kind Viewport names its viewport (wire id; `rid`
    // stays 0, the entry is the mirror's own); kind Proxy its target (has_target false: an
    // unresolved proxy) and whether the node route already tried it for this pointing.
    std::uint32_t viewport_id = 0;
    bool has_target = false;
    std::uint32_t target_id = 0;
    bool route_tried = false;
  };
  // One mesh surface (G5e): `ok` with its payload, or refused (D7) with its reason only.
  //
  // `bytes` is the surface's true GRM1 payload, which region updates
  // write into through `writable`, the same buffer (copied first while anything else holds it).
  // `hash`, the perturb-vertex copy and the /11 body are derived from it on demand and dropped when
  // it changes.
  struct MeshSurf {
    bool ok = false;
    rs2::MeshReason reason = rs2::MeshReason::MeshFormat;
    PayloadPtr bytes;
    std::shared_ptr<PayloadBytes> writable;  // == bytes once the mirror made that copy
    bool perturb = false;  // perturb-vertex applies to this surface (taken at or after its frame)
    std::uint64_t key = 0;  // a fresh number whenever the published bytes change (HC3 payload key)
    std::string hash;      // the SHA-256 of the published bytes; empty until something reads it
    std::int32_t primitive = 0;
    std::int64_t format = 0;
    std::int32_t vertex_count = 0;
    std::int32_t index_count = 0;
    // perturb-vertex: the published copy of `bytes` (built when published, dropped on change).
    mutable PayloadPtr perturbed;
    mutable std::shared_ptr<const skeleton::Box> skin_box;
    // W11b: the /11 body of `bytes` (built at the first snapshot that needs it, then shared).
    mutable std::shared_ptr<const std::vector<std::uint8_t>> body;
  };
  static skeleton::Box skin_bounds(const MeshSurf &surface);
  struct Mesh {
    std::uint32_t id = 0;
    bool hc_dirty = false;  // HC4b: in its table's dirty set (ResMap::mark)
    std::uint64_t rid = 0;  // 0 once freed (a tombstone)
    rs2::MeshStatus status = rs2::MeshStatus::Ok;
    bool has_reason = false;
    rs2::MeshReason reason = rs2::MeshReason::MeshFormat;
    std::uint64_t version = 1;
    rs2::Origin origin = rs2::Origin::Created;  // G8r, as Texture's
    rs2::AdoptedContent adopted_content = rs2::AdoptedContent::None;
    std::vector<MeshSurf> surfaces;
    std::array<float, 6> custom_aabb = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    // W11b (V11Options): the classification and the content serial.
    bool dynamic = false;
    bool promote = false;           // a qualifying change since the last snapshot (auto)
    std::uint64_t born_frame = 0;   // the frame it was created (or adopted) in
    std::uint64_t change_frame = 0;  // the last change frame (0: none yet)
    std::uint64_t content_serial = 1;
  };
  // One shader (G55d). `has_code` false: shader_create'd, no shader_set_code yet.
  struct Shader {
    std::uint32_t id = 0;
    bool hc_dirty = false;  // HC4b: in its table's dirty set (ResMap::mark)
    std::uint64_t rid = 0;
    std::uint64_t version = 1;
    rs2::Origin origin = rs2::Origin::Created;  // G8m: `adopted` for a pre-arm shader
    bool refused = false;                       // G8m: shader_adopt_refused (no code, `reason`)
    rs2::ShaderReason refused_reason = rs2::ShaderReason::ShaderMode;
    bool has_code = false;
    ShaderCopy copy;     // the hook's classification (perturb-shader: hash/size of the new copy)
    // canvas2d: globals_ready(copy), kept with the published table (publish_globals).
    bool globals_ready = false;
    PayloadPtr bytes;    // the GRP1 payload (null when the hook built none)
    // (name, index) -> texture-table id; unresolvable_defaults counts entries whose last set
    // named an unknown texture RID.
    std::map<std::pair<std::string, std::int32_t>, std::uint32_t> default_textures;
    std::map<std::pair<std::string, std::int32_t>, std::uint64_t> unresolvable_defaults;
    // The process material class survives code changes. A converted ShaderMaterial can
    // have exactly the same source as an engine-generated ParticleProcessMaterial.
    bool particle_program = false;
    bool has_ppm = false;
    rs2::BuiltinParticleProcessMaterial ppm;
  };
  // One material parameter as the table keeps it: supported (`param`) or refused (`reason`).
  struct MaterialParam {
    std::uint64_t unknown_tex_rid = 0;
    bool ok = true;
    rs2::MaterialReason reason = rs2::MaterialReason::ParamType;
    rs2::Param param;
  };
  struct Material {
    std::uint32_t id = 0;
    bool hc_dirty = false;  // HC4b: in its table's dirty set (ResMap::mark)
    std::uint64_t rid = 0;
    std::uint64_t version = 1;
    bool has_shader = false;
    std::uint32_t shader = 0;
    bool shader_unknown = false;  // the last shader set named an unknown non-null RID
    std::uint64_t unknown_shader_rid = 0;       // G8m: that RID (0 when none)
    rs2::Origin origin = rs2::Origin::Created;  // G8m: `adopted` for a pre-arm material
    std::map<std::string, MaterialParam> params;
    // P3-CAP: the published form of `params` (wire_params()), rebuilt only when `version` moved
    // since it was built -- every change to `params` bumps `version`. A game's particle
    // materials carry ~64 parameters each; rebuilding all of them every frame was most of the
    // snapshot.
    struct WireParams {
      std::uint64_t version = 0;  // 0: never built (versions start at 1)
      rs2::SharedVector<rs2::Param> params;  // the ok ones, in name order
      bool unsupported = false;              // some parameter is not ok ...
      rs2::MaterialReason reason = rs2::MaterialReason::ParamType;  // ... the first one's reason
      std::vector<std::uint32_t> textures;  // the texture ids of the ok rid parameters
    };
    mutable WireParams wire;
  };
  // One multimesh (PM1), the shadow of GLES3's MultiMesh.
  struct Multimesh {
    std::uint32_t id = 0;
    std::uint64_t rid = 0;  // 0 once freed (a tombstone)
    bool freed = false;
    bool adopted = false;  // PM9: adopted at a late arm (origin Adopted)
    std::uint64_t version = 1;
    std::int32_t instances = 0;
    std::int32_t format = 0;  // RS::MultimeshTransformFormat
    bool colors = false;
    bool custom = false;
    bool indirect = false;
    std::int32_t visible = -1;
    std::uint64_t mesh_rid = 0;   // the last set_mesh RID (0: none)
    std::uint32_t mesh_id = 0;    // its mesh-table id (0: none, or unknown)
    bool unknown_mesh = false;    // mesh_rid names no mesh the table knew at set_mesh
    std::array<float, 6> custom_aabb = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    bool physics_interpolated = false;
    bool buffer_interpolated = false;  // a set_buffer_interpolated since the last allocate
    bool too_large = false;            // instances x stride x 4 > max_payload_bytes: no shadow
    std::shared_ptr<std::vector<float>> buffer;  // the shadow (null when too_large or freed)
    std::uint64_t buffer_serial = 1;
    std::uint64_t noted_version = 0;  // the version of its last state note
  };
  // VS2: one non-root viewport (render-stream.md "Non-root viewports"). `entry` holds every wire
  // field (renders_3d derived by update_3d); the rest is what that derivation reads.
  struct ViewportRec {
    rs2::ViewportEntry entry;
    std::uint64_t rid = 0;
    std::uint32_t texture = 0;     // its `viewport` texture id
    std::uint64_t camera = 0;      // viewport_attach_camera (0: none)
    std::uint64_t scenario = 0;    // viewport_set_scenario (0: none)
    bool disable_3d = false;
    // An adopted renders_3d stands in for the camera / world the walk did not hand over, until
    // viewport_attach_camera / viewport_set_scenario names the real one.
    bool adopt_camera = false;
    bool adopt_world = false;
    bool ever_3d = false;
  };
  enum class Kind : std::uint8_t { Canvas, Item };
  struct Target {
    Kind kind;
    std::uint32_t id;
  };

  // All private helpers expect mutex_ held.
  std::uint32_t &once_id_counter(OnceTable table);
  // Identity taps: only omit-op applies. Advances the epoch when not dropped.
  void create_canvas(std::uint64_t rid, std::uint64_t frame, rs2::Origin origin);
  void create_item(std::uint64_t rid, std::uint64_t frame, rs2::Origin origin);
  inline bool dropped_identity(const char *op, std::uint64_t frame);
  // Mutation taps: omit-op, then omit-update. Advances the epoch when not dropped.
  bool dropped(const char *op, std::uint64_t frame);
  inline bool omit_op_matches(const char *op, std::uint64_t frame) const;
  Item *find_item(std::uint64_t rid);  // HC4a: marks the item dirty
  void free_rid_locked(std::uint64_t rid, std::uint64_t frame);
  inline const Item *peek_item(std::uint64_t rid) const;  // HC4a: a read, no mark
  bool find_target(std::uint64_t rid, Target *out) const;
  // Looks the item up for a mutating op: unknown -> unknown() (pre-existing-object, or counted
  // under Skip), an item untracked because of the cap -> silently ignored.
  Item *item_for(std::uint64_t rid, const char *op, std::uint64_t frame);
  // Strict: the sticky pre-existing-object failure. Skip: counts the call and remembers `rid`.
  void unknown(std::uint64_t rid, const char *op, std::uint64_t frame);
  bool skip_unknown() const { return unknown_policy_ == rs2::UnknownItemPolicy::Skip; }
  // Skip: the ids of every known item whose parent chain reaches an unknown RID.
  std::set<std::uint32_t> withheld_ids() const;
  bool is_withheld(const Item &item) const;
  // Skip: gives every published item of the subtree rooted at `id` a fresh wire id.
  void rekey_subtree(std::uint32_t id);
  void rekey_items(const std::map<std::uint32_t, std::uint32_t> &renamed);
  // Skip: `rid` stops being unknown (freed, or a recycled RID value created anew); the items
  // parented to it are orphaned, as the engine orphans the children of a freed item.
  bool forget_unknown(std::uint64_t rid);
  void fail(rs2::FailureReason reason, const std::string &detail);
  void session_unsupported(const char *op, rs2::UnsupportedReason reason);
  std::vector<std::uint32_t> *children_of(rs2::ParentKind kind, std::uint32_t id);
  void detach(Item *item);
  // Appends one command (cap checked) and bumps content_version.
  void push_command(Item *item, rs2::Command &&command, std::uint64_t frame);
  // HC6: appends a default command (the capacity check of push_command first) and returns it to
  // be filled in place; null when the item is at its command cap. A caller that makes it name a
  // resource counts the reference (count_refs) once it is filled.
  rs2::Command *emplace_command(Item *item, std::uint64_t frame);
  bool command_room(Item *item, std::uint64_t frame);  // false: the cap's failure is recorded
  // `rect` with perturb-glyph applied when it is active at `frame`.
  rs2::Rect4 perturbed_glyph(const rs2::Rect4 &rect, std::uint64_t frame) const;
  // `point` with perturb-vertex applied when it is active at `frame` (G5d).
  rs2::Point2 perturbed_vertex(const rs2::Point2 &point, std::uint64_t frame) const;
  // D11 for a /4 op's texture argument: fills command->has_tex/tex and returns true, or turns
  // the command into an `unsupported` one named `op` (canvas-texture-headless or
  // unknown-texture) and returns false.
  bool geometry_texture(std::uint64_t texture, const char *op, const Item &item,
                        rs2::Command *command);
  // Shared prologue of the /4 taps: the item to record into, or nullptr (dropped / unknown).
  inline Item *geometry_item(std::uint64_t rid, const char *op, std::uint64_t frame);
  // A texture argument as a command: tex id / null, or false for an unknown RID.
  bool texture_ref(std::uint64_t rid, bool *has_tex, std::uint32_t *tex) const;
  Texture *find_texture(std::uint64_t rid);
  bool texture_referenced(std::uint32_t id) const;
  struct Particles;
  // How many holders name each id of one resource table. Ids are dense and never reused within a
  // session, so an id indexes the vector; an id past its end has no holder.
  struct RefCounts {
    std::vector<std::uint32_t> holders;
    void count(std::uint32_t id, bool retain) {
      if (retain) {
        if (id >= holders.size()) {
          holders.resize(static_cast<std::size_t>(id) + 1, 0);
        }
        ++holders[id];
      } else if (id < holders.size() && holders[id] != 0) {
        --holders[id];
      }
    }
    bool any(std::uint32_t id) const { return id < holders.size() && holders[id] != 0; }
  };
  // The references that keep a freed resource's tombstone. Every change to a holder's referencing
  // state goes through count_refs(): release what it named before the change (or before the holder
  // leaves its table), retain what it names after.
  struct References {
    RefCounts textures;
    RefCounts meshes;
    RefCounts multimeshes;
    RefCounts particles;
  };
  References refs_;
  inline void count_refs(const rs2::Command &command, bool retain);
  inline void count_refs(const rs2::SharedVector<rs2::Command> &commands, bool retain);
  inline void count_refs(const rs2::Param &param, bool retain);
  inline void count_refs(const Item &item, bool retain);
  inline void count_refs(const Texture &texture, bool retain);
  inline void count_refs(const Material &material, bool retain);
  inline void count_refs(const Shader &shader, bool retain);
  inline void count_refs(const Multimesh &mm, bool retain);
  inline void count_refs(const Particles &p, bool retain);
  // reference_count_difference() with mutex_ held.
  std::string reference_difference() const;
  // The shadow oracle's check of one *_referenced answer.
  void shadow_references() const;
  // Takes `id` out of the table: a `freed` tombstone while a command names it,
  // gone otherwise.
  inline void retire_texture(std::uint32_t id);
  // `canvas2d` adds a canvas texture's maps and shading; no other kind reads it.
  static rs2::TextureEntry wire_entry(const Texture &texture, bool canvas2d = false);
  // A canvas texture's status and reason: the diffuse alone under canvas2d, else the channels too.
  void settle_canvas_status(Texture *canvas) const;
  // The four numbers canvas2d carries for `shading`; mutex_ held (logs the first one not finite).
  std::array<float, 4> wire_shading(const CanvasShading &shading);
  // canvas2d: records that `canvas` names `rid` as a map.
  void note_canvas_map(const Texture &canvas, std::uint64_t rid);
  // canvas2d: the id a map that names `rid` carries, 0 when there is none to carry.
  std::uint32_t map_texture_id(std::uint64_t rid, bool allow_pending = false) const;
  // canvas2d: `rid` was freed; the maps naming it fall back to the engine's default.
  void forget_map_rid(std::uint64_t rid);
  // canvas2d, in snapshot() once pending_ids_ is settled: resolves every map, adding the canvas
  // textures that moved to `visit`. True when a live one has a map that cannot be delivered.
  bool resolve_canvas_maps(std::vector<std::uint32_t> *visit);
  // VS2 (mutex_ held). The live entry `vp` names for a new tap, or null: the root (ignored) or an
  // unknown RID (the unknown-RID rule, counted).
  ViewportRec *viewport_for(std::uint64_t vp, const char *op, std::uint64_t frame);
  // renders_3d from the camera, disable_3d and the scenario's instances; turning true adds the
  // sticky viewport-3d entry.
  void update_3d(ViewportRec *v);
  void scenario_moved(std::uint64_t scenario);  // update_3d of every viewport on `scenario`
  void instance_leave(std::uint64_t instance);  // the instance leaves its scenario
  // A new viewport entry (and its texture) for `rid`; null when `rid` is 0 or already known.
  ViewportRec *make_viewport(std::uint64_t rid, rs2::Origin origin);
  void free_viewport(std::uint32_t id);
  // The proxy resolution order; returns 0 adjacency/adopt, 1 rid, 2 texture, -1 unresolved.
  int resolve_proxy(std::uint64_t base, std::uint64_t viewport, std::uint32_t *target) const;
  // VS2 node route events (unresolved_proxy_uses): `tex` named by a consumer (item RID, 0 none);
  // the consumers of a proxy that just turned unresolved and untried, found by one scan.
  void note_proxy_use(std::uint32_t tex, std::uint64_t item) {
    if (!unresolved_untried_.empty() && unresolved_untried_.count(tex) != 0) queue_proxy_use(tex, item);
  }
  inline void queue_proxy_use(std::uint32_t tex, std::uint64_t item);
  void queue_existing_consumers(std::uint32_t id);
  // Points proxy `t` (id `id`) at `target` (`ok`) or unresolved; true when the entry changed.
  bool point_proxy(std::uint32_t id, Texture *t, bool ok, std::uint32_t target);
  void count_route(int route, bool adopt);
  // A new proxy entry for `proxy` (a recycled RID's old entry retired first).
  Texture *make_proxy(std::uint64_t proxy, rs2::Origin origin);
  // One hop through an `ok` proxy.
  inline std::uint32_t read_through(std::uint32_t id) const;
  // The generalized root-only handlers' viewport resolution: 0 the root, 1 a live entry (*out),
  // 2 not live (non-root-viewport recorded), 3 unknown (unknown-RID rule applied).
  int handler_viewport(std::uint64_t viewport, const char *op, std::uint64_t frame,
                       ViewportRec **out);
  // G8kw: a finished job's hash and bytes move into the entry (no-op without one).
  static void settle(Texture *texture);
  // G8kf: a texture a snapshot carried as `delivery-pending`, once its job is gone, takes its next
  // version (true when it did). Needs the lock.
  static inline bool resolve_pending(Texture *texture);
  void reset_basis(Texture *texture);
  void invalidate_live_basis(Texture &texture);
  void invalidate_generated(Generated &made);
  void clear_live_basis();
  void consider_live_basis(Texture &texture);
  // Settles every variant of an image the eligibility rules refuse.
  static bool decline_basis(Texture &texture, const BasisConfig &config);
  // Whether the image has this variant, without an outcome or a job, queued or running.
  static bool basis_open(const Texture &texture, GeneratedKind kind, const BasisConfig &config);
  bool submit_basis(Texture &texture, GeneratedKind kind);
  bool attach_basis(Texture &texture, std::uint32_t id, const BasisJob &job);
  static void set_generated(Generated *made, const BasisJob::Outcome &outcome);
  // Gives the texture the outcome of a job for its content, whatever texture or image that job was for.
  bool take_basis_outcome(Texture &texture, std::uint32_t id, const BasisJob &job);
  std::size_t service_live_basis();
  // Whether an image of this copy can enter the ASTC queue of a live-only stream for this variant.
  bool astc_eligible(const PayloadCopy &copy, bool updated, GeneratedKind kind) const;
  // Whether this ASTC job of the image's current content is wanted and unfinished.
  bool astc_unsettled(const Texture &texture, GeneratedKind kind) const;
  // Brings the entry's pending names in line with astc_unsettled(). A change is a mutation.
  void announce_astc(Texture &texture);
  HintSource hint_source(const Texture &settled) const;
  BasisSubmit basis_submit_;
  bool live_basis_only_ = false;
  BasisConfig live_basis_config_;
  BasisDemand live_basis_demand_;
  bool live_basis_rescan_ = false;
  bool basis_can_prepare_ = true;
  std::function<bool()> basis_running_;
  std::set<std::uint32_t> astc_pending_;  // the textures with a pending name
  bool astc_recheck_ = false;  // some demand left since the last service
  LiveBasisStats live_basis_stats_;
  std::list<Deferred> live_basis_deferred_;
  std::set<std::uint32_t> live_basis_unsettled_;
  // Retain even superseded running jobs until completion so they still occupy a slot.
  std::vector<BasisJobPtr> live_basis_jobs_;
  // add_warm_image(), by content hash. Their jobs have texture id 0, which no texture has.
  struct WarmImage {
    PayloadCopy copy;
    PayloadPtr bytes;
    PerKind<bool> settled;
    PerKind<BasisJobPtr> done;  // the finished jobs, null while unsettled and when the pool is gone
  };
  struct WarmWork {
    std::string hash;
    GeneratedKind kind;
    bool operator==(const WarmWork &) const = default;
  };
  std::unordered_map<std::string, WarmImage> warm_images_;
  std::list<WarmWork> warm_unsettled_;  // in hint order, those with a running job included
  bool warm_job_wanted(const BasisJob &job) const;
  void clear_warm_images();
  // Meshes (G5e).
  Mesh *find_mesh(std::uint64_t rid);  // HC4b: marks the mesh (a write)
  const Mesh *peek_mesh(std::uint64_t rid) const;
  // A mesh tap's prologue: omit-op (and the epoch), then the entry, or nullptr (counted unknown).
  Mesh *mesh_for(std::uint64_t rid, const char *op, std::uint64_t frame);
  // One surface as the table keeps it, perturb-vertex applied when active at `frame`.
  MeshSurf mesh_surface(const MeshSurfaceInput &input, std::uint64_t frame);
  // HC3: writes `write` into `surface`'s payload (copy-on-write); true when the published bytes
  // change (the region's bytes differ, or perturb-vertex starts applying and moves a bit).
  bool apply_region(MeshSurf *surface, const MeshRegionWrite &write, std::uint64_t frame);
  // HC3: the bytes a snapshot publishes for `surface` (perturb-vertex's copy when it applies).
  // Marks `bytes` published: the next region write copies it first.
  PayloadPtr publish_surface(MeshSurf *surface);
  // HC3: `surface`'s SHA-256 of its published bytes, computed once per content (`dynamic`: count
  // it as a dynamic surface's hash).
  const std::string &surface_hash(MeshSurf *surface, bool dynamic);
  // HC3: whether this snapshot computes the hashes of dynamic surfaces (set_dynamic_hash_readers).
  inline bool dynamic_hashes_read() const;
  static void recompute_mesh_status(Mesh *mesh);
  bool mesh_referenced(std::uint32_t id) const;
  // Takes `id` out of the table: a `freed` tombstone while a command names it, gone otherwise.
  void retire_mesh(std::uint32_t id);
  // W11b: with V11Options enabled, a dynamic mesh's entry carries `dynamic`, its serial and bodies.
  // HC3: publishes each `ok` surface's bytes into `payloads` (when non-null) under the surface's
  // wire hash. A dynamic surface nobody hashes carries its key and publishes nothing there.
  // HC4b: `payloads` gets the (hash, bytes) pairs the entry puts in the payload map.
  rs2::MeshEntry wire_mesh(Mesh *mesh, std::vector<std::pair<std::string, PayloadPtr>> *payloads);
  // The shadow oracle's twin: the same entry and pairs without touching the mesh's caches.
  rs2::MeshEntry wire_mesh_peek(const Mesh &mesh,
                                std::vector<std::pair<std::string, PayloadPtr>> *payloads) const;
  // W11b: one content change of `mesh` at `frame` (V11Options): the serial and the classification.
  void mesh_changed(Mesh *mesh, std::uint64_t frame);
  // W11b: promotes `mesh` at the snapshot when V11Options says so.
  void classify_mesh(Mesh *mesh);
  // Multimeshes (PM1).
  Multimesh *find_multimesh(std::uint64_t rid);
  // A multimesh tap's prologue: the entry (null: counted unknown) and omit-op (out->omitted).
  Multimesh *multimesh_for(std::uint64_t rid, const char *op, std::uint64_t frame,
                           MultimeshCall *out);
  // Floats per instance in the shadow (the engine's set_buffer layout for the format).
  static std::uint32_t multimesh_stride(const Multimesh &mm);
  bool multimesh_referenced(std::uint32_t id) const;
  // One accepted change of `mm` (version + 1, the epoch, the result).
  inline void multimesh_moved(Multimesh *mm, MultimeshCall *out);
  // The shadow's bytes changed at `frame`: the serial moves (stale-buffer aside).
  void multimesh_buffer_moved(Multimesh *mm, std::uint64_t frame);
  // A writable shadow, copied first when a published snapshot still shares it.
  std::vector<float> *multimesh_writable(Multimesh *mm);
  // Patches `count` floats at `offset` of instance `index`'s shadow; true when a bit changed.
  bool multimesh_patch(Multimesh *mm, std::int32_t index, std::uint32_t offset,
                       const float *values, std::uint32_t count, std::uint64_t frame);
  rs2::MultimeshEntry wire_multimesh(const Multimesh &mm) const;
  void note_multimesh(const Multimesh &mm, std::uint64_t frame);
  // Particles (PM5).
  Particles *find_particles(std::uint64_t rid);
  bool particles_referenced(std::uint32_t id) const;
  inline void particles_moved(Particles *p, ParticlesCall *out);
  rs2::ParticlesEntry wire_particles(const Particles &p, bool notes) const;
  void note_particles(const Particles &p, std::uint64_t frame);
  void retire_particles(Particles *p, std::uint64_t frame);
  // Shaders and materials (G55d).
  Shader *find_shader(std::uint64_t rid);
  Material *find_material(std::uint64_t rid);
  // Whether every global `copy` reads is in the published table with the type it declares.
  bool globals_ready(const ShaderCopy &copy) const;
  // Builds the table of globals that snapshot() sends, before anything reads a shader's status,
  // and re-judges the shaders that read a name whose presence or declared type moved. Shaders are
  // judged against the published table and nothing else (globals_ready), so an `ok` shader finds
  // each of its globals in the table of the same state.
  void publish_globals();
  void rejudge_global_readers(const std::set<std::string> &names);
  // The engine has freed the texture `rid` (GlobalsTable::texture_freed).
  void global_texture_gone(std::uint64_t rid);
  void shader_verdict_changed(Shader &shader);
  // The scan's refusal after resolving globals and the process material class.
  std::string shader_reason(const Shader &shader) const;
  // Records `code` into `shader` (classification and payload, perturb-shader applied at `frame`).
  void take_shader_code(Shader *shader, const ShaderCodeInput &code, std::uint64_t frame) const;
  rs2::ShaderEntry wire_shader(const Shader &shader) const;
  // P3-TM: whether `shader` is an `ok` wire shader whose `uses` names `time` (wire_shader's
  // status rules, without building the entry).
  bool reads_time(const Shader &shader) const;
  rs2::MaterialEntry wire_material(const Material &material) const;
  bool unresolved_shader_defaults(const Material &material) const;
  // Called only when a shader enters or leaves the unresolved-default state, under mutex_.
  // Returns the RIDs of the materials that took a new version.
  std::vector<std::uint64_t> shader_defaults_changed(std::uint32_t shader);
  // P3-CAP: material.wire, brought up to date with material.version.
  static const Material::WireParams &wire_params(const Material &material);
  // A decoded Variant as a wire Param (`tex` already resolved by the caller for a rid); false
  // with `reason` set for an unsupported value.
  bool to_param(const std::string &name, const DecodedParam &value, rs2::Param *out,
                rs2::MaterialReason *reason) const;
  // D9: the material id an item draws with (own, or up the parent chain while
  // use_parent_material), 0 for none. `cyclic` is set when that chain is a parent cycle: the
  // answer then moves with the number of items as well.
  std::uint32_t effective_material(const Item &item, bool *cyclic = nullptr) const;
  // render-stream.md "Unsupported operations": the effective material is unsupported,
  // names an unsupported shader, or names a texture parameter or default texture whose entry is
  // unsupported (or unresolvable).
  bool material_unsupported(std::uint32_t material_id) const;
  // Iterates over one container's child list.
  void find_ties(const std::vector<std::uint32_t> &children,
                 std::vector<rs2::UnsupportedRef> *out) const;

  // --- the persistent published item and canvas state -----------
  // Resource ids referenced by the published items' multimesh and particle commands.
  struct ItemsPublished {
    std::set<std::uint32_t> multimeshes;
    std::set<std::uint32_t> particles;
  };
  // What the published state holds of one item, by wire id: whether its entry is in pub_items_,
  // what it contributes to the counts (published only), its own item-level entries (in the order
  // the walk adds them), its effective material and the inputs that decide it (D9).
  struct PubItem {
    bool counted = false;
    std::vector<std::uint32_t> multimeshes;  // add_multimesh ids, one per command
    std::vector<std::uint32_t> particles;    // add_particles ids, one per command
    std::vector<rs2::UnsupportedRef> own;
    std::uint32_t material = 0;  // the effective material it counts in material_users_ (0: none)
    bool has_material_key = false;
    std::array<std::uint32_t, 5> material_key = {};
    // `own` holds for the published command list, `own_flags` and `material`, while no texture,
    // mesh or verdict the item reads moved (that rederives every item).
    bool own_valid = false;
    bool cyclic = false;  // in cyclic_items_
    std::uint8_t repeat_refused = 0;  // counted in repeat_refused_: 1 set_repeat, 2 mirroring
    std::uint8_t own_flags = 0;
    std::uint64_t material_walk = 0;  // the last publication that rederived its descendants
  };
  // The unknown_items account and the withheld set, as the full walk takes them.
  void publish_items(const std::set<std::uint32_t> &withheld, ItemsPublished *out);
  // The W11b/HC2 stable content_version of `item` into `state` (the published entry): updates
  // the item's digest cache when its counter moved (the incremental walk) ...
  void refresh_cv(Item *item);
  void stamp_cv(const Item &item, rs2::ItemState *state) const;
  // A repeated item's published form. repeat_plan walks to the source and up; repeat_build widens
  // the recorded list, repeat_refresh keeps that in the item and repeat_apply puts it (and a custom
  // rectangle over all copies) into `state`, which holds the recorded ones.
  void set_item_repeat(std::uint64_t item, const repeat::Own &own, bool mirroring, const char *op,
                       std::uint64_t frame);
  // On an engine that keeps the mirroring on the canvas's child entry, ends it: that entry is gone.
  void end_canvas_entry_mirroring(Item *item);
  // After a change above or at `root`: recomputes `repeated` below it and marks what is repeated.
  void repeat_mark(std::uint32_t root);
  repeat::Plan repeat_plan(const Item &item) const;
  void repeat_build(const Item &item, const repeat::Plan &plan, RepeatPublished *out) const;
  void repeat_refresh(Item *item);
  static void repeat_apply(const RepeatPublished &published, rs2::ItemState *state);
  // ... or, for the shadow oracle, computes what it would be without touching the cache.
  void stamp_cv_fresh(const Item &item, rs2::ItemState *state) const;
  // render-stream.md "Unsupported operations", D9, PM1, PM5: an item's own entries (not
  // draw-index-tie). `memo` holds per-snapshot material verdicts.
  void own_entries(const Item &item, std::map<std::uint32_t, bool> *memo,
                   std::vector<rs2::UnsupportedRef> *out) const;
  // A texture an item-level unsupported-texture entry names (its own status, or its diffuse's).
  bool texture_entry_unsupported(std::uint32_t id) const;
  // The shadow oracle's full walk (the snapshot as it was built before HC4a), with no side effect.
  struct FullWalk {
    std::vector<rs2::ItemState> items;
    std::vector<rs2::CanvasState> canvases;
    std::vector<rs2::UnsupportedRef> item_level;
    ItemsPublished refs;
    bool withheld_differs = false;  // the incremental withheld set is not withheld_ids()
    // HC4b: the resource tables, the payload map, the name index and what they derive, as the
    // full walk built them (full_walk_resources).
    std::vector<rs2::TextureEntry> textures;
    std::vector<rs2::MeshEntry> meshes;
    std::vector<rs2::ShaderEntry> shaders;
    std::vector<rs2::MaterialEntry> materials;
    std::map<std::string, PayloadPtr> payloads;
    std::map<std::string, NameCount> names;
    std::vector<std::uint32_t> jobs;  // the texture ids a worker still holds (Captured::pending)
    bool keyed_surfaces = false;
    std::uint64_t keyed_bytes = 0;
    bool time_read = false;
  };
  void full_walk_items(const std::set<std::uint32_t> &withheld, FullWalk *out) const;
  void full_walk_resources(FullWalk *out) const;
  void shadow_compare(const FullWalk &walk, const ItemsPublished &refs, Captured *captured);
  Captured hc_shadow_prev_captured_;  // HC4b: the previous snapshot with its payloads and names

  struct RecoverDependent {
    std::uint32_t owner = 0;
    std::uint8_t kind = 0;  // 0: material, 1: draw, 2: defaults, 3: instance, 4: proxy, 5: canvas diffuse
    const char *op = nullptr;  // static command name for an item
    std::size_t command = 0;
    std::uint64_t generation = 0;
    rs2::CommandKind restore = rs2::CommandKind::Unsupported;
  };
  void note_recover_locked(std::uint64_t rid, RecoverDependent dependent);
  void note_command_recover(std::uint64_t rid, const Item &item, const char *op,
                            rs2::CommandKind restore, std::size_t index);
  void erase_recover_locked(std::uint64_t rid);
  enum class RecoverBy { Replace, Adopt };
  RecoverInfo resolve_recover_locked(std::uint64_t rid, RecoverBy path);
  static void copy_texture_content(Texture *target, const Texture *by);
  RefusalDependents recover_dependents_locked(std::uint64_t rid, std::size_t cap) const;
  bool recover_commands_ = false;
  bool recover_on_ = false;
  bool recover_republish_ = true;
  RidMap<std::vector<RecoverDependent>> recover_index_;
  RidMap<std::vector<RecoverDependent>> staged_recover_index_;
  std::unordered_set<std::uint64_t> staged_refused_;
  std::uint64_t recover_entries_ = 0, recover_peak_ = 0;
  RecoverIndexReport recover_counts_;

  mutable std::mutex mutex_;
  std::uint64_t epoch_ = 0;
  bool publish_pending_ = false;          // G8kf: GRC_TEXTURE_PENDING=publish
  std::uint64_t pending_published_ = 0;   // delivery-pending entries snapshots carried
  std::set<std::uint32_t> pending_ids_;   // the textures the snapshot being taken carries as pending
  std::uint64_t drop_frame_ = 0;
  std::string omit_op_;
  std::atomic<bool> omit_armed_{false};  // HC6: !omit_op_.empty(), readable without mutex_
  bool process_wide_ = false;  // Mirror(ProcessWide): set before the first reset(), then fixed
  std::uint64_t omit_from_frame_ = 0;
  std::uint64_t perturb_glyph_frame_ = 0;
  std::uint64_t perturb_vertex_frame_ = 0;
  bool carry_shader_time_ = false;  // P3-TM
  V11Options v11_;                  // W11b (survives reset())
  bool hint_watch_ = false;         // Resource hints (survives reset())
  std::atomic<bool> once_viewports_tracked_{false};
  std::set<std::uint32_t> once_particles_;
  bool once_reads_time_ = false;
  bool viewports_live_ = false;     // VS2 (survives reset())
  std::map<std::uint32_t, ViewportRec> viewports_;  // by id
  std::unordered_map<std::uint64_t, std::uint32_t> viewport_by_rid_;
  std::unordered_map<std::uint64_t, std::uint32_t> rt_viewport_;  // render-target RID -> viewport id
  std::uint32_t next_viewport_id_ = 1;
  std::uint64_t activation_counter_ = 0;
  std::unordered_map<std::uint64_t, std::uint64_t> instance_scenario_;  // instance -> scenario
  std::unordered_map<std::uint64_t, std::uint64_t> scenario_instances_;  // scenario -> count
  std::set<std::uint32_t> unresolved_untried_;  // unresolved proxies the node route has not tried
  std::map<std::uint32_t, std::uint64_t> proxy_uses_;  // queued consumer events: proxy id -> item RID (0: none)
  struct HintWatch {
    std::uint32_t id = 0;
    std::shared_ptr<TextureJob> job;
    PayloadPtr bytes;
  };
  std::vector<HintWatch> hint_watched_;
  std::uint32_t stale_dynamic_mesh_ = 0;  // W11b stale-dynamic: the frozen mesh (0: none yet)
  bool serving_index_ = true;
  bool dynamic_hash_readers_ = true;      // HC3: set_dynamic_hash_readers (reset() restores it)
  std::uint64_t next_surface_key_ = 1;    // HC3: MeshSurf::key (never reused in a session)
  double shader_time_ = 0.0;        // P3-TM: the last set_shader_time()
  bool degenerate_host_size_ = false;
  // G6b (Q3a, Q3b): the arm-time global canvas transform reference and the latest value the root
  // viewport set; the root's snap_2d flags.
  rs2::Xform global_reference_ = rs2::kIdentityXform;
  rs2::Xform global_current_ = rs2::kIdentityXform;
  bool snap_transforms_ = false;
  bool snap_vertices_ = false;
  struct RootCalls {
    std::optional<std::uint32_t> cull_mask;
    std::optional<bool> snap_transforms;
    std::optional<bool> snap_vertices;
  };
  rs2::RootView root_view_locked() const;
  template <typename Value>
  void note_root_call(std::uint64_t viewport, std::optional<Value> RootCalls::*field, Value value);
  int canvas2d_ = 0;
  std::map<std::uint64_t, RootCalls> root_calls_;  // by viewport RID; survives reset()
  std::uint64_t global_shader_calls_ = 0;          // survives reset(), as root_calls_ does
  GlobalsTable globals_;
  // canvas2d: the published table (Snapshot::globals), the declared types of its names, and the
  // texture table id each sampler's RID had when it was built (0: none, the global is left out).
  // A call marks it dirty; a RID that gains, loses or changes its id is seen by publish_globals().
  struct GlobalSampler {
    std::uint64_t rid = 0;
    std::uint32_t id = 0;
  };
  std::shared_ptr<const std::vector<rs2::Param>> pub_globals_;
  std::map<std::string, std::int32_t> pub_global_types_;
  std::vector<GlobalSampler> global_samplers_;
  bool globals_dirty_ = false;
  std::vector<GlobalShaderVerdict> rejudged_;  // until take_global_shader_verdicts()
  rs2::RootView root_start_;                       // the root query and the clear colour
  bool canvas_texture_headless_ = false;
  // canvas2d: the canvas textures with a map, and every RID named as one (a superset, so that a
  // free of anything else costs one lookup).
  std::set<std::uint32_t> mapped_canvases_;
  std::unordered_set<std::uint64_t> map_rids_;
  bool shading_nonfinite_logged_ = false;
  // D11 (G5d): a canvas_texture_create returned RID() this session (sticky until reset()). On a
  // headless host it makes RID() on the /4 geometry ops ambiguous. A create with a non-null RID
  // (a rendered host, or the opt-in headless shim's private RID) does not set it.
  bool canvas_texture_created_ = false;
  rs2::UnknownItemPolicy unknown_policy_ = rs2::UnknownItemPolicy::Strict;
  std::size_t max_items_ = rs2::kMaxLiveItems;
  std::size_t max_commands_ = rs2::kMaxCommandsPerItem;
  std::unordered_set<std::uint64_t> unknown_rids_;  // Skip: named, not yet freed
  std::uint32_t next_canvas_id_ = rs2::kRootCanvasId + 1;
  std::uint32_t next_item_id_ = 1;
  std::uint64_t root_viewport_rid_ = 0;
  std::map<std::uint32_t, Canvas> canvases_;  // ordered by id
  std::map<std::uint64_t, LightRec> lights_;
  std::map<std::uint32_t, CanvasLightSets> canvas_lights_;
  std::map<std::uint64_t, std::vector<std::uint32_t>> light_viewport_canvases_;
  std::map<std::uint32_t, std::uint64_t> light_canvas_first_attach_;
  std::uint64_t next_light_canvas_attach_ = 0;
  std::uint32_t next_light_id_ = 1;
  bool light_nonfinite_logged_ = false;
  // the items, ordered by id. Every mutable access
  // marks the item dirty, so the next snapshot revisits exactly the items a hook touched: read
  // through find()/all(), write through mut()/emplace()/erase(), and mut_all() marks every item
  // (a rare whole-table change: a material freed, a recycled unknown RID).
  class ItemMap {
   public:
    using Map = std::map<std::uint32_t, Item>;
    const Item *find(std::uint32_t id) const {
      const auto it = map_.find(id);
      return it != map_.end() ? &it->second : nullptr;
    }
    Item *mut(std::uint32_t id) {
      const auto it = map_.find(id);
      if (it == map_.end()) {
        return nullptr;
      }
      mark(&it->second);
      return &it->second;
    }
    Item &emplace(std::uint32_t id, Item item) {
      Item &placed = map_.emplace(id, std::move(item)).first->second;
      placed.dirty = false;
      mark(&placed);
      return placed;
    }
    void erase(std::uint32_t id) {
      if (map_.erase(id) != 0) {
        gone_.push_back(id);
      }
    }
    void clear() {
      map_.clear();
      dirty_.clear();
      gone_.clear();
      all_dirty_ = true;
    }
    const Map &all() const { return map_; }
    Map &mut_all() {
      all_dirty_ = true;
      return map_;
    }
    std::size_t size() const { return map_.size(); }
    bool empty() const { return map_.empty(); }
    // The snapshot's own bookkeeping writes (digest caches, `published`): no mark.
    Map &unmarked() { return map_; }
    void mark(Item *item) {
      if (item->dirty || all_dirty_) {
        return;
      }
      if (skip_dirty_ && (++skip_counter_ % 16) == 0) {
        ++dropped_;  // hc-skip-dirty: this mark is lost
        return;
      }
      item->dirty = true;
      dirty_.push_back(item->state.id);
    }
    std::vector<std::uint32_t> dirty_;  // ids marked since the last snapshot (some may be gone)
    std::vector<std::uint32_t> gone_;   // ids erased since the last snapshot
    bool all_dirty_ = true;             // every item (and the first snapshot after reset)
    bool skip_dirty_ = false;           // the hc-skip-dirty sabotage
    std::uint64_t skip_counter_ = 0;
    std::uint64_t dropped_ = 0;

   private:
    Map map_;
  };
  ItemMap items_;
  // a resource table (textures, meshes, shaders,
  // materials), ordered by id, with ItemMap's discipline: read through find()/at()/all(), write
  // through mut()/emplace()/erase()/mut_all(), each of which marks what it touches, so the next
  // snapshot revisits exactly those entries. unmarked() is the snapshot's own bookkeeping.
  template <typename T>
  class ResMap {
   public:
    using Map = std::map<std::uint32_t, T>;
    const T *find(std::uint32_t id) const {
      const auto it = map_.find(id);
      return it != map_.end() ? &it->second : nullptr;
    }
    const T &at(std::uint32_t id) const { return map_.at(id); }
    std::size_t count(std::uint32_t id) const { return map_.count(id); }
    T *mut(std::uint32_t id) {
      const auto it = map_.find(id);
      if (it == map_.end()) {
        return nullptr;
      }
      mark(id, &it->second);
      return &it->second;
    }
    T &emplace(std::uint32_t id, T value) {
      T &placed = map_.emplace(id, std::move(value)).first->second;
      placed.hc_dirty = false;
      mark(id, &placed);
      return placed;
    }
    bool erase(std::uint32_t id) {
      if (map_.erase(id) == 0) {
        return false;
      }
      gone_.push_back(id);
      return true;
    }
    void clear() {
      map_.clear();
      dirty_.clear();
      gone_.clear();
      all_dirty_ = true;
    }
    const Map &all() const { return map_; }
    typename Map::const_iterator begin() const { return map_.begin(); }
    typename Map::const_iterator end() const { return map_.end(); }
    Map &mut_all() {
      all_dirty_ = true;
      return map_;
    }
    std::size_t size() const { return map_.size(); }
    bool empty() const { return map_.empty(); }
    Map &unmarked() { return map_; }
    void mark(std::uint32_t id) {
      const auto it = map_.find(id);
      if (it != map_.end()) {
        mark(id, &it->second);
      }
    }
    void mark(std::uint32_t id, T *value) {
      if (value->hc_dirty || all_dirty_) {
        return;
      }
      if (skip_dirty_ && (skip_id_ == id || (skip_id_ == 0 && published_.count(id) != 0))) {
        skip_id_ = id;  // hc-skip-dirty-texture: every mark of this entry is lost from here on
        ++dropped_;
        return;
      }
      value->hc_dirty = true;
      dirty_.push_back(id);
    }
    // The ids to visit (marked or erased since the last call, ascending, unique), and the flags
    // cleared; every id when the whole table moved (`*all` set).
    std::vector<std::uint32_t> take(bool *all) {
      std::vector<std::uint32_t> out;
      *all = all_dirty_;
      if (all_dirty_) {
        out.reserve(map_.size() + gone_.size());
        for (auto &entry : map_) {
          entry.second.hc_dirty = false;
          out.push_back(entry.first);
        }
        out.insert(out.end(), gone_.begin(), gone_.end());
      } else {
        out.reserve(dirty_.size() + gone_.size());
        for (std::uint32_t id : dirty_) {
          const auto it = map_.find(id);
          if (it != map_.end()) {
            it->second.hc_dirty = false;
          }
          out.push_back(id);
        }
        out.insert(out.end(), gone_.begin(), gone_.end());
      }
      std::sort(out.begin(), out.end());
      out.erase(std::unique(out.begin(), out.end()), out.end());
      dirty_.clear();
      gone_.clear();
      all_dirty_ = false;
      return out;
    }
    std::vector<std::uint32_t> dirty_;  // ids marked since the last take() (some may be gone)
    std::vector<std::uint32_t> gone_;   // ids erased since the last take()
    bool all_dirty_ = true;
    // hc-skip-dirty-texture (textures only): the first entry marked after it was published loses
    // that mark and every later one. `published_` is the snapshot's record of published ids.
    bool skip_dirty_ = false;
    std::uint32_t skip_id_ = 0;
    std::uint64_t dropped_ = 0;
    std::unordered_set<std::uint32_t> published_;

   private:
    Map map_;
  };

  // HC4a: the published tables (every snapshot shares them, chunk by chunk) and what they derive.
  bool pub_valid_ = false;  // false: the next snapshot rebuilds everything
  rs2::SharedTable<rs2::ItemState> pub_items_;
  rs2::SharedTable<rs2::CanvasState> pub_canvases_;
  std::unordered_map<std::uint32_t, PubItem> pub_;
  // Draw-index ties: each container's tie representatives, and
  // how many ties name each representative.
  std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> item_ties_;
  std::map<std::uint32_t, std::vector<std::uint32_t>> canvas_ties_;
  std::unordered_map<std::uint32_t, std::uint32_t> tie_count_;
  // The item-level unsupported entries by item id (non-empty only), sorted within an item, and
  // their concatenation (rebuilt only when an item's entries changed).
  std::map<std::uint32_t, std::vector<rs2::UnsupportedRef>> level_;
  std::vector<rs2::UnsupportedRef> item_level_;
  // Counts of resource references and items per effective material.
  std::map<std::uint32_t, std::uint32_t> mm_refs_;
  std::map<std::uint32_t, std::uint32_t> pt_refs_;
  std::map<std::uint32_t, std::uint32_t> material_users_;
  // The published items whose effective material comes out of a parent cycle, and the number of
  // items it was last derived with.
  std::set<std::uint32_t> cyclic_items_;
  std::size_t material_item_count_ = 0;
  std::uint64_t material_walk_ = 0;  // counts publications (PubItem::material_walk)
  // The inputs other items' derived entries read, as of the last snapshot: a change recomputes
  // every item's entries (rare: a texture or mesh turning unsupported, a verdict moving). HC4b:
  // kept per marked texture and mesh (`tex_key_`: a texture's own unsupported-or-pending bit and
  // its diffuse link, nonzero only; `bad_meshes_`: the unsupported meshes), so the snapshot
  // compares only what moved; `hc_inputs_moved_` tells publish_items to rederive every item.
  std::unordered_map<std::uint32_t, std::uint64_t> tex_key_;
  std::unordered_set<std::uint32_t> bad_meshes_;
  bool hc_inputs_moved_ = false;
  bool hc_verdict_inputs_moved_ = false;  // a texture or shader moved (material verdicts)
  std::map<std::uint32_t, bool> mm_verdicts_;
  std::map<std::uint32_t, bool> pt_verdicts_;
  std::map<std::uint32_t, bool> material_verdicts_;
  // --- the published resource tables and what they derive ---
  // One resource entry's share of the payload map and the name index: the (hash, bytes) pairs it
  // puts in the map, the names it adds (rs_captured.h *_entry_names), and the bytes of its keyed
  // surfaces, which are in neither.
  struct ResName {
    std::string hash;
    std::uint64_t payload_bytes = 0;
    NameKind kind = NameKind::Main;
  };
  struct ResShare {
    std::vector<std::pair<std::string, PayloadPtr>> payloads;
    std::vector<ResName> names;
    bool dynamic_mesh = false;
    std::uint64_t keyed_bytes = 0;
  };
  rs2::SharedTable<rs2::TextureEntry> pub_textures_;
  rs2::SharedTable<rs2::MeshEntry> pub_meshes_;
  rs2::SharedTable<rs2::ShaderEntry> pub_shaders_;
  rs2::SharedTable<rs2::MaterialEntry> pub_materials_;
  std::unordered_map<std::uint32_t, ResShare> tex_share_;
  std::unordered_map<std::uint32_t, ResShare> mesh_share_;
  std::unordered_map<std::uint32_t, ResShare> shader_share_;
  // The payload map every snapshot shares (copy-on-write), with each hash's number of entries
  // naming it, and the name index (NameIndex) with its inline counts under `inline_max_`.
  PayloadMap pub_payloads_;
  struct PayloadUsers {
    std::uint32_t total = 0;
    std::uint32_t dynamic = 0;
  };
  std::unordered_map<std::string, PayloadUsers> payload_users_;
  NameIndex pub_names_;
  std::size_t pub_dynamic_surfaces_ = 0;
  PayloadKeys pub_dynamic_only_;
  PayloadMap pub_serving_;
  std::uint64_t inline_max_ = 0;
  std::uint64_t inline_count_ = 0;
  std::uint64_t inline_count_without_astc_ = 0;
  std::uint64_t inline_count_variants_ = 0;
  std::uint64_t keyed_bytes_ = 0;  // Captured::keyed_bytes: the sum over mesh_share_
  // Textures a worker or a pending recovery still holds (revisited every snapshot), the ids of
  // the published meshes with keyed surfaces, the published `ok` shaders reading TIME, the
  // published shaders and materials with a /11 form, and the texture and mesh tombstones.
  std::set<std::uint32_t> tex_jobbed_;
  std::unordered_set<std::uint32_t> keyed_meshes_;
  std::unordered_set<std::uint32_t> time_shaders_;
  std::unordered_set<std::uint32_t> tex_tombstones_;
  std::unordered_set<std::uint32_t> mesh_tombstones_;
  bool res_dynamic_readers_ = true;  // the dynamic_hash_readers_ the published meshes were built at
  std::vector<std::uint32_t> tex_recheck_;  // textures the last snapshot erased (key recheck)
  void res_share_update(ResShare *old, ResShare now);
  void res_refresh_serving(const std::string &hash);
  void res_names_add(const ResName &name, int delta);
  // The published resource state cleared (the next snapshot rebuilds every entry).
  void res_clear();
  // The resource tables, payload map and name index for the textures `tex_visit` names (and
  // erased since) and the marked meshes, shaders and materials. `jobs`: the published textures
  // a worker still holds (G8kw), by id.
  void res_publish_resources(const std::vector<std::uint32_t> &tex_visit,
                             std::vector<std::pair<std::uint32_t, std::shared_ptr<TextureJob>>> *jobs);
  std::set<std::uint32_t> withheld_prev_;
  std::set<std::uint32_t> unknown_parent_ids_;  // Skip: items whose parent is an unknown RID
  bool hc_stale_derived_ = false;       // the hc-stale-derived sabotage, armed
  bool hc_stale_derived_used_ = false;  // ... and spent
  // The shadow oracle (GRC_HC_SHADOW=1).
  bool hc_shadow_ = false;
  std::string hc_shadow_failure_;
  bool hc_shadow_have_prev_ = false;
  rs2::Snapshot hc_shadow_prev_;       // the previous snapshot as published
  rs2::Snapshot hc_shadow_prev_full_;  // ... and as the full walk built it
  ResMap<Texture> textures_;  // ordered by id, tombstones included (HC4b: marked writes)
  RidMap<std::uint32_t> texture_by_rid_;
  std::uint32_t next_texture_id_ = 1;
  ResMap<Mesh> meshes_;  // ordered by id, tombstones included (G5e; HC4b: marked writes)
  // HC6: the mesh's id and its node in meshes_ (stable until erased; a mesh leaves this map, its
  // RID cleared, before its entry can leave the table).
  struct MeshRef {
    std::uint32_t id = 0;
    Mesh *mesh = nullptr;
  };
  struct Skeleton {
    std::uint32_t id = 0;
    bool two_d = false;
    // Count transforms with at least one nonfinite component as they are written.
    // An unchanged pose needs no scan at publication.
    std::size_t nonfinite = 0;
    bool publishable() const { return two_d && !nonfinite; }
    void write(std::size_t index, const float *value);
    std::vector<float> pose{1, 0, 0, 1, 0, 0};  // base, then six floats per bone
  };
  skeleton::Grids skeleton_grids_;
  void publish_skeletons(rs2::Snapshot &out);
  RidMap<Skeleton> skeletons_;
  std::uint32_t next_skeleton_id_ = 1;
  void update_skeleton_items(std::uint64_t rid, bool freed);
  void resolve_skeleton(Item &item);

  RidMap<MeshRef> mesh_by_rid_;
  std::uint32_t next_mesh_id_ = 1;
  // PM1: multimeshes (tombstones included), the options (survive reset()) and the state notes.
  std::map<std::uint32_t, Multimesh> multimeshes_;
  RidMap<std::uint32_t> multimesh_by_rid_;
  std::uint32_t next_multimesh_id_ = 1;
  MultimeshOptions mm_options_;
  std::uint32_t stale_buffer_multimesh_ = 0;  // stale-buffer: the frozen multimesh (0: none yet)
  std::vector<MultimeshStateNote> multimesh_notes_;
  // PM5: emitters (tombstones included), the options (survive reset()), the state notes and the
  // emit log (the pending emits of the frame being built, and the published tail).
  struct Particles {
    std::uint32_t id = 0;
    std::uint64_t rid = 0;  // 0 once freed
    bool adopted = false;   // PM7: origin `adopted`
    bool freed = false;
    std::uint64_t version = 1;
    std::uint64_t wire_version_skew = 0;  // drop-restart: versions the wire does not see
    std::uint64_t restarts_dropped = 0;   // drop-restart/drop-events: restarts the wire does not see
    std::uint64_t emits_dropped = 0;      // freeze-drop-events: emits the wire does not see
    bool mode_2d = false;
    bool emitting = false;
    std::int32_t amount = 0;
    bool one_shot = false;
    std::int32_t fixed_fps = 30;  // GLES3's default
    bool interpolate = true;
    bool fractional_delta = false;
    bool local = false;
    std::int32_t draw_order = 0;
    std::int32_t transform_align = 0;
    bool trails = false;
    std::uint32_t seed = 0;
    std::uint64_t restarts = 0;
    std::uint64_t emits = 0;
    std::uint64_t process_requests = 0;
    std::uint64_t material_rid = 0;
    std::uint32_t material_id = 0;
    bool unknown_material = false;
    std::vector<std::uint64_t> pass_rids;
    std::vector<std::uint32_t> pass_ids;
    std::vector<bool> pass_unknown;
    std::uint64_t sub_rid = 0;
    std::uint32_t sub_id = 0;
    bool unknown_sub = false;
    std::shared_ptr<std::vector<float>> floats;  // 31 + 12 x poses, wire order
    std::uint64_t noted_version = 0;
  };
  std::map<std::uint32_t, Particles> particles_;
  RidMap<std::uint32_t> particles_by_rid_;
  std::uint32_t next_particles_id_ = 1;
  ParticlesOptions pt_options_;
  bool drop_restart_done_ = false;
  std::vector<ParticlesStateNote> particles_notes_;
  std::vector<rs2::ParticleEmit> pending_emits_;
  std::shared_ptr<const rs2::EmitTail> emit_tail_;
  // `only` null: every live emitter, drawers from one walk of the items. Otherwise the emitters it
  // names (particles id -> drawing item RIDs the queue saw), the items walked only for those that
  // need work and came with none (counted in *scans).
  PpmResolveCandidates ppm_resolve_candidates_locked(
      const std::map<std::uint32_t, std::vector<std::uint64_t>> *only,
      std::uint64_t *scans) const;
  // LAR4: the process-material queue (see take_ppm_candidates()).
  bool ppm_queue_on_ = false;
  std::vector<std::pair<std::uint32_t, std::uint64_t>> ppm_queue_;  // (particles id, item RID or 0)
  std::vector<std::uint32_t> ppm_queue_materials_;  // material ids whose shader binding changed
  std::atomic<bool> ppm_queued_{false};
  std::uint64_t ppm_scans_ = 0;
  void queue_ppm(std::uint32_t particles, std::uint64_t item);
  bool ppm_needs_locked(const Particles &p) const;
  // G55d: shaders and materials (no tombstones, D5).
  ResMap<Shader> shaders_;  // HC4b: marked writes
  RidMap<std::uint32_t> shader_by_rid_;
  std::uint32_t next_shader_id_ = 1;
  ResMap<Material> materials_;  // HC4b: marked writes
  RidMap<std::uint32_t> material_by_rid_;
  std::uint32_t next_material_id_ = 1;
  rs2::ShaderPolicy shader_policy_ = rs2::ShaderPolicy::Source;
  // LAR3: the pending queue (see take_pending_material_refs()).
  struct QueuedMaterialRef {
    std::uint64_t item = 0;      // the item (0: a material's shader reference with no item)
    std::uint64_t material = 0;
    std::uint64_t shader = 0;    // 0: the item's own material is unknown
  };
  bool material_refs_queue_on_ = false;
  std::vector<QueuedMaterialRef> material_refs_queue_;
  std::atomic<bool> material_refs_queued_{false};
  std::uint64_t material_refs_scans_ = 0;
  void queue_material_ref(std::uint64_t item, std::uint64_t material, std::uint64_t shader);
  std::uint64_t perturb_shader_frame_ = 0;
  rs2::Filter default_filter_ = rs2::Filter::Linear;   // the server's initial values
  rs2::Repeat default_repeat_ = rs2::Repeat::Disabled;  // (renderer_viewport.h:114-115)
  RidMap<std::uint32_t> canvas_by_rid_;
  // The item's id and its node in items_ (a std::map node, stable
  // until erased), so a hooked call reaches the item with one flat-table probe. Kept in step with
  // items_ by create_item, rekey_subtree, free_rid and reset.
  struct ItemRef {
    std::uint32_t id = 0;
    Item *item = nullptr;
  };
  RidMap<ItemRef> item_by_rid_;
  // HC2: the storage of re-records found equal to the published list and of lists a new one
  // replaced, reused by the next canvas_item_clear so a steady re-record allocates nothing.
  CommandPool command_pool_;
  CommandDigestScratch digest_scratch_;  // refresh_cv
  std::size_t repeat_sources_ = 0;       // items with an own repeat
  // Published items refused their copies, by the source's call: the canvas-repeat entries.
  std::array<std::uint32_t, 2> repeat_refused_ = {};
  static_assert(CommandPool::kMaxBytes + CommandDigestScratch::kMaxBytes <= 512u << 10);
  std::unordered_set<std::uint64_t> untracked_items_;
  std::vector<rs2::Failure> failures_;
  std::vector<rs2::UnsupportedRef> session_unsupported_;
  MirrorStats stats_;
};

inline const Mirror::Item *Mirror::peek_item(std::uint64_t rid) const {
  const auto it = item_by_rid_.find(rid);
  return it != item_by_rid_.end() ? it->second.item : nullptr;
}

inline void Mirror::queue_proxy_use(std::uint32_t tex, std::uint64_t item) {
  const auto placed = proxy_uses_.emplace(tex, item);
  if (!placed.second && placed.first->second == 0) {
    placed.first->second = item;  // an item to search beats none
  }
}

// --- process-wide mirror ------------------------------------------------------

// Turns the hook taps on or off. Enabling from disabled starts a new session
// (Mirror::reset()). Disabling keeps the state readable by mirror_snapshot().
void mirror_enable(bool enabled);
bool mirror_enabled();

void mirror_set_root(std::uint64_t viewport_rid, std::uint64_t canvas_rid, const rs2::Xform &xform);
void mirror_fail_root_query(const std::string &detail);
void mirror_fail_root_size_enforce(const std::string &detail);
void mirror_set_degenerate_host_size(bool on);
void mirror_set_canvas_texture_headless(bool on);
void mirror_set_unknown_item_policy(rs2::UnknownItemPolicy policy);
void mirror_set_caps(std::size_t max_items, std::size_t max_commands);
void mirror_set_drop_frame(std::uint64_t frame);
void mirror_set_omit_op(const std::string &op, std::uint64_t from_frame);
void mirror_set_perturb_glyph(std::uint64_t from_frame);
void mirror_set_perturb_vertex(std::uint64_t from_frame);
// Configure dynamic hash logging and HTTP payload indexing on the process-wide mirror.
void mirror_set_payload_readers(bool hash_log, bool serving);
void mirror_set_perturb_shader(std::uint64_t from_frame);
void mirror_set_shader_policy(rs2::ShaderPolicy policy);
void mirror_set_multimesh(const Mirror::MultimeshOptions &options);
void mirror_set_particles(const Mirror::ParticlesOptions &options);
std::uint64_t mirror_epoch();
Captured mirror_snapshot(std::uint64_t seq, std::uint64_t frame, bool retain_once_pending = false,
                         bool private_once = false, Mirror::OnceIds *once_ids = nullptr);
MirrorStats mirror_stats();

// The process-wide Mirror, for the hook taps. Callers check mirror_enabled()
// first; the object itself does not.
Mirror &mirror_instance();
// LS3: destroys the process-wide Mirror (every table, payload, option and published map) and
// installs a new one. Main thread, mirror disabled, off-main writers quiesced.
void mirror_release();

}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_MIRROR_H
