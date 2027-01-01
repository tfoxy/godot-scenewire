// The pass-through recording hooks.
//
// Every hook records what it saw and then calls the function pointer that
// occupied the slot, with the identical arguments. The hooks are plain
// functions whose first parameter is the `this` pointer, which is exactly the
// Itanium ABI of the member functions they stand in for.
//
// Hooks come in two tiers. The eight gate -1 hooks are REQUIRED: a record that
// does not name one of them is refused. Every hook added after gate -1 is
// OPTIONAL: a record that does not name it (one written by an older
// calibrator) still loads, the hook is simply not installed, and the omission
// is recorded in calibration-check.json (`hook_plan`) and counters.json
// (`hooks_omitted`, with that hook's count written as null).

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "calib.h"
#include "rs2_snapshot.h"
#include "rs_texture_source.h"
#include "rs_adopt.h"
#include "rs_mirror.h"
#include "rs_texture_payload.h"
#include "rs_texture_worker.h"
#include "rs_warm.h"
#include "vtable.h"

namespace grc {

// Resolves the ClassDB method binds the hooks use to describe an Image. Safe to
// call more than once; a failure disables image details rather than capture.
void hooks_init_image_binds();

// True when Image.get_width/get_height/get_format/get_data_size all resolved.
bool hooks_image_details_available();

// HTR (rs_texture_release.h): makes the 1x1 FORMAT_L8 placeholder a released texture_2d_create
// forwards (main thread, before the vptr store), or says why not. Idempotent. Dropped at
// deinitialize.
bool hooks_release_placeholder_create(std::string *why);
void hooks_release_placeholder_drop();

// Gate 2 (G2a): true when, beyond those, Image.has_mipmaps and the image_ptr
// interface function resolved, so texture_2d_create/_update can copy payload
// bytes at the hook. A stream refuses at arm without it.
bool hooks_image_payload_available();

// Records the calling thread as the main thread: the texture hook log marks
// every other caller "other" (loader threads). Called at SCENE initialisation.
void hooks_set_main_thread();
// Main thread only. Called after the original draw returns, while the hook is still active.
void hooks_set_after_draw(void (*callback)());
// The same after RenderingServer::sync, on an engine without a frame callback. Not called for a
// sync inside a draw or inside this callback.
void hooks_set_after_sync(void (*callback)());
#if SCENEWIRE_DEV_PATHS
void hooks_set_before_draw(void (*callback)());
#endif

// Counts only off-main readers of per-arm state. Callers re-check their enabled flag after
// entering. An off-main standby decision is inherited by all nested guards.
class OffmainGuard {
 public:
  explicit OffmainGuard(bool enabled = true, const char *test_site = nullptr);
  ~OffmainGuard();
  OffmainGuard(const OffmainGuard &) = delete;
  OffmainGuard &operator=(const OffmainGuard &) = delete;
  bool counted() const { return counted_; }
  bool standby() const { return standby_; }
 private:
  bool counted_ = false;
  bool standby_ = false;
  bool previous_standby_ = false;
};
int hooks_offmain_inflight();
bool hooks_offmain_standby();
uint64_t hooks_test_uncounted_accesses();
bool hooks_test_freed_registered();
bool hooks_test_inflight_delay(std::unique_lock<std::mutex> *guard);
// Test-only lifetime gate: serializes delayed readers with arm release. Empty with no delay.
std::unique_lock<std::mutex> hooks_test_arm_release();

// GRC_VALIDATION_LOG, set once at SCENE initialisation before the
// vtable is patched. Off (the default) skips the validation logs that fill counters.json
// `captured`; counters.json carries `validation_log` so a validation runner can assert it.
void hooks_set_validation_log(bool on);
bool hooks_validation_log();

// GRC_RESOURCE_FORMATS / GRC_RESOURCE_MAX_PAYLOAD_BYTES, set at arm before the
// texture hook log starts. `limit_cached_decodes` (rigid3d versions 2 and 3): a cached decode above the
// payload limit is not taken, so a warm cache gives the entry an empty one gives. A version 2
// receiver refuses a picture that names a larger body.
void hooks_set_resource_policy(const rs::FormatPolicy &formats, uint64_t max_payload_bytes,
                               bool limit_cached_decodes = false);

// G8kw (rs_texture_worker.h): GRC_TEXTURE_WORKERS, set at arm before the texture hook log starts.
// The pool itself is started and stopped by entry.cpp; a copy goes to it only while it runs.
void hooks_set_texture_workers(const rs::TextureWorkerConfig &config);

// The engine's decoder for data bytes, for rs::set_block_decoder().
rs::DecodedPixels hooks_decode_block(const rs::DecodedShape &shape, const uint8_t *data, std::size_t size);

struct HookPlan {
  std::vector<SlotReplacement> replacements;
  std::vector<std::string> planned;  // hooks the record names, in install order
  std::vector<std::string> omitted;  // optional hooks the record does not name
  std::string missing_required;      // first required hook the record lacks, or empty
};

// Matches every hook against the record. Returns false (with `missing_required`
// set) when the record does not name a required hook; optional hooks it does
// not name land in `omitted` and are not installed. Also remembers the
// omissions for hooks_counters_json().
bool hooks_plan(const Calibration &calib, HookPlan *plan);

// One-line description of a plan, for the calibration-check entry.
std::string hooks_plan_detail(const HookPlan &plan);

// The 1-based main-loop iteration now in progress, matching a fixture's own
// frame counter (the frame callback runs after process and draw). Captures
// carry it so an expected call can be placed in time.
void hooks_set_frame(uint64_t frame);
// The current hook stamp (LATE-RES: a post-arm node_added adoption stamps its mirror taps with the
// same frame the other hooks of the iteration use).
uint64_t hooks_current_frame();
// VS5: while non-zero, the hook log stamps main-thread lines with this
// frame instead of the hook stamp. The frame callback sets it to F around the publish path (the
// node route and its registry re-resolution, which run after hooks_set_frame(F + 1) and before
// stream_publish(F)), so their lines carry the frame of the transaction they are published in.
// The hook log only: the mirror's own stamps, hence the wire, do not move.
void hooks_set_log_frame(uint64_t frame);

// When calibration provides all twelve multimesh slots, the session declares add_multimesh
// and the mirror enables its multimesh table.
bool hooks_multimesh_planned();

// When calibration provides all 33 particles slots, the session declares add_particles
// and the mirror enables its particles table.
bool hooks_particles_planned();

// Viewport capture requires all twenty viewport slots.
//   hooks_set_viewports       before hooks_plan(), at load: GRC_VIEWPORTS!=off (`enabled`; off: the
//                             family is skipped, neither planned nor omitted) and
//                             GRC_VIEWPORT_SABOTAGE=no-adjacency (the proxy hooks' adjacent
//                             viewport is always 0; a test knob, never on the wire).
//   hooks_viewports_planned   the last hooks_plan() planned all twenty (the family is indivisible).
//   hooks_set_viewports_live  after hooks_plan(), activates the family when all twenty hooks
//                             were planned. The registry can then track viewports and proxies
//                             in standby as well as while armed.
void hooks_set_viewports(bool enabled, bool no_adjacency);
// canvas2d: call before hooks_plan(), at load. Keeps the root view's setters hooked whatever
// GRC_VIEWPORTS says, in the armed, standby and lean tables, and switches the mirror's root view
// on. hooks_canvas2d_planned(): the last hooks_plan() planned all of them.
void hooks_set_canvas2d(int enabled);
std::string hooks_canvas2d_refusal(bool headless, bool pump);
bool hooks_canvas2d_planned();
bool hooks_viewports_planned();
void hooks_set_viewports_live();
bool hooks_viewports_live();
// VS2: the mirror taps that mint or re-version a texture id outside a hooked call
// (Mirror::adopt_viewport with its default proxy, Mirror::adopt_proxy,
// Mirror::proxy_node_route_result), paired with the hook log's matching taps under the texture order
// lock, so the log's ids keep naming the mirror's. rs_adopt.cpp must call these instead of the
// mirror directly. No-ops when nothing is streaming. Before the log starts (the arm walk) the log
// queues its half (ResourceLog::hold_viewports_until_start).
void hooks_adopt_viewport(const rs::Mirror::AdoptedViewport &viewport, uint64_t frame);
void hooks_adopt_proxy(uint64_t proxy, uint64_t base, uint64_t viewport, uint64_t frame);
// VS2: a pre-arm placeholder a registered proxy names, adopted in the mirror and the hook log.
void hooks_adopt_placeholder(uint64_t rid, uint64_t frame);
// VS2 (D9): whether instance_set_scenario (hooked in standby too, while viewports are live) left a
// live instance in `scenario`.
bool hooks_scenario_has_instance(uint64_t scenario);
// VS2 (D9): seeds the mirror with the instance -> scenario membership the hooks kept before the arm
// (Mirror::seed_scenario_instances), so a late mirror's renders_3d counts pre-arm instances as a
// born one does. Main thread, after mirror_enable and set_viewports, before the adoption walk.
void hooks_seed_mirror_scenarios(uint64_t frame);
void hooks_proxy_node_route_result(uint64_t proxy, uint64_t viewport, uint64_t frame);
// VS2: an adopted viewport's render-target RID (rendered host), mapped in the mirror and the hook
// log as hook_viewport_get_texture's taps map it (no RS call).
void hooks_adopt_viewport_texture(uint64_t viewport, uint64_t rt, uint64_t frame);
// VS2: an unresolved proxy re-resolved against its current registry record once its base is known
// (rs_adopt.cpp resolve_unresolved_proxies): hook_texture_proxy_update's two taps with that base and
// viewport, under the texture order lock, so log ids and versions stay the mirror's.
void hooks_reresolve_proxy(uint64_t proxy, uint64_t base, uint64_t viewport, uint64_t frame);

// Set before arming so the shader hooks capture uses of `TIME` and track the clock.
// See render-stream.md "Transaction record".
void hooks_set_shader_time_carried(bool carried);

// Adoption (rs_adopt.h): registers a texture that existed before arm in the
// mirror and the hook log, through the hooks' own copy path (the host decode and the worker), as a
// texture_2d_create of `image_object` (an Image the caller keeps alive for the call) with origin
// `adopted`. False, registering nothing, when the RID is already known or nothing is streaming.
// `decoded` (optional) reports a host-decoded payload.
bool hooks_adopt_texture(uint64_t rid, void *image_object, rs2::AdoptedContent content,
                         const char *source, bool *decoded);
// Prepare a body at the arm without publishing it; adoption still happens at first reference.
// Build the same body/worker job as a captured image without registering a mirror entry.
rs::PayloadCopy hooks_flipbook_texture_copy(void *image_object, rs::PayloadPtr *bytes,
                                            rs::TextureJobPtr *job);
bool hooks_warm_texture(void *image_object, rs::WarmBody *out);
bool hooks_adopt_texture_warm(uint64_t rid, rs::WarmBody body, rs2::AdoptedContent content,
                              const char *source, bool *decoded);
bool hooks_warm_promote(const std::shared_ptr<rs::WarmTaskBase> &task);
// The same for a mesh read back through mesh_get_surface (its custom AABB, position xyz and
// size xyz); the hook's retained-buffer cache takes its surfaces, so a later region update
// re-hashes them as for any mesh.
bool hooks_adopt_mesh(uint64_t rid, const std::vector<rs::AdoptSurface> &surfaces,
                      const float custom_aabb[6]);

// A main-thread reload suppresses only its temporary textures' create, path and free calls.
// Other RIDs retain their ordinary hook behavior. End only after a successful begin, after
// releasing the temporary resource so its free remains inside the scope.
struct ReloadScopeCounts {
  uint64_t creates = 0;
  uint64_t frees = 0;
  uint64_t extra = 0;
};
bool hooks_reload_scope_begin();
void hooks_reload_scope_end(ReloadScopeCounts *out);

// Adoption (rs_adopt.h): pre-arm shaders and materials.
// hooks_internal_begin/end bracket the capture's own temporary objects on this thread (the
// reentrancy flag): shader_create_from_code writes the code it receives into `code_out` and the
// RID into `rid_out` instead of the mirror and the hook log; shader_set_code and free pass
// straight through. The hooks_adopt_* calls register what rs_adopt.cpp read back, through the
// hooks' own copy and decode paths, in the mirror and the hook log, with origin `adopted`; each
// is a no-op when nothing is streaming. hooks_adopt_shader / _material return false, registering
// nothing, for a RID the mirror already knows.
void hooks_internal_begin(std::string *code_out, uint64_t *rid_out);
void hooks_internal_end();
bool hooks_adopt_shader(uint64_t rid, const std::string &code);
bool hooks_adopt_shader_refused(uint64_t rid, rs2::ShaderReason reason);
// Hands the resource log the shaders that the mirror has judged again since the last call.
void hooks_log_global_verdicts();
void hooks_adopt_default_texture(uint64_t shader, const std::string &name, uint64_t texture,
                                 int32_t index, rs::TextureProof proof = rs::TextureProof::Unknown);
bool hooks_adopt_material(uint64_t material, uint64_t shader,
                          const std::vector<rs::AdoptParam> &params);
// The references a frame-boundary resolution completes: the item's material and the material's
// shader, set again now that the mirror knows them (canvas_item_set_material /
// material_set_shader as the hooks would have declared them).
void hooks_adopt_item_material(uint64_t item, uint64_t material);
void hooks_adopt_material_shader(uint64_t material, uint64_t shader);
void hooks_adopt_instance_param(uint64_t item, const std::string &name, const void *variant);

// PM7 (rs_adopt.h adopt_particles_ref): pre-arm emitters.
// hooks_adopt_particles registers an adopted emitter (Mirror::particles_adopt) with its hook-log
// line; hooks_adopt_particles_subemitter links an adopted emitter's subemitter once that one is
// known, as particles_set_subemitter. (LAR4 removed hooks_internal_material: PM7's temporary
// ParticleProcessMaterial is gone.)
bool hooks_adopt_particles(uint64_t rid, const rs::Mirror::ParticlesAdopt &adopt);
void hooks_adopt_particles_subemitter(uint64_t particles, uint64_t subemitter);

// PM9 (late-arm multimesh adoption; rs_adopt.h adopt_multimesh_ref): registers an adopted
// multimesh (Mirror::multimesh_adopt) with its hook-log line, as multimesh_create would have.
bool hooks_adopt_multimesh(uint64_t rid, rs::Mirror::MultimeshAdopt adopt);

// PM9 (late-arm canvas texture adoption; rs_adopt.h adopt_canvas_texture_ref): registers an
// adopted canvas texture (Mirror::canvas_texture_adopt) with its hook-log line, as
// canvas_texture_create + set_channel would have. `shading` matters under canvas2d only.
bool hooks_adopt_canvas_texture(uint64_t rid, uint64_t diffuse, uint64_t normal, uint64_t specular,
                                int32_t filter, int32_t repeat, const rs::CanvasShading &shading = {});

// Serialised counters and captured values.
std::string hooks_counters_json(uint64_t frames_total, uint64_t frames_armed);

// G8kc: evidence/texture-cache.json, each hooked texture's path, D7 source key and cache outcome
// (written only under GRC_TEXTURE_CACHE_DIR).
std::string hooks_texture_cache_json();
// Forgets the previous stream's notes and paths (called when the cache is opened for a stream).
void hooks_reset_texture_cache_notes();

// Releases arm-owned caches after the off-main count reaches zero.
std::size_t hooks_release_arm();
std::size_t hooks_mesh_buffers_held();
// GRC_TEST_INFLIGHT_DELAY_MS (test only): see hooks.cpp g_test_inflight_delay_ms.
void hooks_set_test_inflight_delay_ms(uint32_t ms, bool materialize = false, bool admission = false);

// Total number of intercepted calls across all hooks.
uint64_t hooks_total_calls();

}  // namespace grc

namespace grc {
void hooks_attachment_release();
void hooks_attachment_close();
bool hooks_attachment_drained();
// Main thread: a hooked draw, or the callback of a hooked sync, is on the stack. It holds an attachment reader, so waiting for
// hooks_attachment_drained() here would never end.
bool hooks_in_draw();
void hooks_attachment_open();
void hooks_attachment_reset();
uint64_t hooks_entries();
std::map<std::string, uint64_t> hooks_method_counts();
void hooks_lean_close();
bool hooks_lean_drained();
}  // namespace grc
