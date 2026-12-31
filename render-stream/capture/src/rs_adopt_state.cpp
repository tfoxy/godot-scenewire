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

#include "rs_adopt_internal.h"

namespace grc {
namespace rs {

namespace rs_adopt_impl {
GDExtensionMethodBindPtr g_bind[kBindCount] = {};
bool g_binds_resolved = false;
GDExtensionMethodBindPtr g_vp_bind[kVpBindCount] = {};
bool g_vp_binds_resolved = false;
std::atomic<bool> g_vp_live{false};
std::atomic<bool> g_node_route_live{false};
std::thread::id g_vp_main;
// Render-target texture RID -> its adopted viewport, learned at arm through the hooked
// viewport_get_texture (rendered host; the registry has no record of a viewport created before the
// hooks). Main thread; cleared at each arm.
std::unordered_map<std::uint64_t, std::uint64_t> g_adopted_rt;

std::unordered_map<std::uint64_t, std::uint64_t> g_item_nodes;
// Entered RIDs are always a subset of the node map, even while no viewer asks for a pass.
std::unordered_set<std::uint64_t> g_tag_entered;
bool g_tag_no_reentry = false;
// G8m: the walk's items that draw with a material (own or inherited), for their instance params.
std::vector<std::uint64_t> g_walk_material_items;
// G8m: guards g_item_nodes once SceneTree.node_added can write it (any thread that adds a node).
std::mutex g_node_mutex;

// The tags and options the arm's walk read with, kept for the node_added adoption (LATE-RES).
Tags g_item_tags;
ItemReadOptions g_item_read;

// Only the arm thread records phases. Nested phases charge exclusive time to their own bucket;
// frame-boundary/lazy adoption and off-main hooks do not read the clock for these diagnostics.
constinit thread_local AdoptMaterialStats *g_arm_profile = nullptr;

constinit thread_local ArmTime g_arm_phase = nullptr;
constinit thread_local std::uint64_t g_arm_since = 0;
constinit thread_local std::uint64_t (*g_arm_clock)() = now_ns;

std::atomic<bool> g_res_active{false};
// LAR2: the RenderingServer is the dummy (adopt_resources_begin), for the multimesh rules (O3).
std::atomic<bool> g_res_dummy_host{false};
std::atomic<int> g_res_fault{0};
std::thread::id g_res_main;
std::mutex g_res_mutex;  // guards the census, the refused map and the stats
AdoptResourceStats g_res_stats;
ReloadStats g_reload_stats;
std::vector<ReloadEntry> g_reload_entries;
std::size_t g_reload_entries_dropped = 0;

RidMap<Refusal> g_refused;
std::atomic<std::uint32_t> g_refused_textures{0};
std::vector<RefusalRecord> g_refusal_records;
std::uint64_t g_refusal_records_dropped = 0;
RefusalCounts g_refusal_counts;

// LAR6 (design R4 "Off-main references"): a reference from another thread to a kind whose adoption
// reads a getter (the getters, the TextServer and the resource cache are main-thread only, R6) is
// queued here, once per RID, and materialized at the frame boundary (adopt_frame_drain). It
// replaces "stays unknown until a main-thread reference". g_queue_mutex is a leaf: never held
// across an engine, mirror, registry or g_res_mutex call.
std::mutex g_queue_mutex;
std::vector<std::pair<std::uint64_t, RefKind>> g_queue;
RidMap<std::uint8_t> g_queued;  // 1: queued; 0: freed while queued (skipped at the drain)
std::atomic<bool> g_queue_nonempty{false};

// Main-thread admission/drain; frees may cancel from a hooked engine thread. This mutex is
// a leaf and is never held while calling the engine, registry or mirror.
std::mutex g_stage_mutex;
std::deque<std::uint64_t> g_stage_queue;
std::unordered_set<std::uint64_t> g_stage_pending;
AdoptStageStats g_stage_stats;

std::uint64_t (*g_stage_clock)() = nullptr;
constinit thread_local std::uint64_t g_stage_current = 0;

Census g_census;

std::unordered_map<std::uint64_t, TextureProof> g_texture_proofs;  // under g_res_mutex
std::unordered_set<std::uint64_t> g_canvas_resource_rids;  // Class-proven wrappers, never images.

// GL: the canvas items whose draws named a texture RID that arrived without proof. Recorded for
// cold references only (materialize returns before this for known and refused RIDs), read once by
// the guard, which then forgets the RID. Integers only, so off-main draws may record too.
std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> g_texture_draw_items;  // g_res_mutex

// Held images are moved out before any engine reference is released.
RidMap<std::unique_ptr<RefSlot>> g_reload_sources;
RidMap<WarmEntry> g_warm;

std::uint64_t g_warm_insertions = 0;

void warm_put_locked(std::uint64_t rid, WarmEntry entry) {
  g_warm[rid] = std::move(entry);
  ++g_warm_insertions;
}
WarmStats g_warm_stats;
bool g_warm_census_at_warm = false;

GDExtensionPtrBuiltInMethod g_array_size = nullptr;

CensusWalk g_census_walk;
std::atomic<bool> g_census_wanted{false};

GDExtensionMethodBindPtr g_reload_bind[kReloadBindCount] = {};

GDExtensionPtrBuiltInMethod g_reload_bytes_resize = nullptr;
GDExtensionInterfacePackedByteArrayOperatorIndex g_reload_bytes_index = nullptr;

std::set<std::pair<std::uint64_t, std::uint64_t>> g_mat_refused_items;    // (item, material)
std::set<std::pair<std::uint64_t, std::uint64_t>> g_mat_refused_shaders;  // (material, shader)
// D12: a CanvasItemMaterial template shader adopted before its engine RID was named (no getter
// returns it), keyed by mode, under a key no engine RID can take (RID validators are 31-bit, so
// the top bit is never set); re-keyed to the RID the first hooked call names.
std::map<int, std::uint64_t> g_cim_synthetic;

MatTags g_mat_tags;

// the node map's second user, and the sabotage
// meta-before-ready's early identities (resolved in node_added, before the node's _ready).
std::atomic<bool> g_tag_active{false};
bool g_tag_before_ready = false;

bool g_node_added_connected = false;

std::unordered_map<std::uint64_t, ShaderDescriptor> g_shader_descriptors;
std::unordered_map<std::uint64_t, std::vector<ServerParameter>> g_shader_parameters;
std::unordered_map<std::uint64_t, MaterialValues> g_material_values;

std::set<std::uint64_t> g_ppm_unresolved;  // shader RIDs counted unresolved (once each)

std::mutex g_pta_mutex;  // the stats and the subemitter waits
EmitterAdoptStats g_pta_stats;
// LAR6: refused emitters and process materials (PM7's g_pta_refused and g_pta_refused_materials)
// are the one refused map's (Refusal::Particles, Refusal::ProcessMaterial), never retried.
// An adopted emitter whose recorded subemitter the mirror did not know yet: subemitter RID ->
// parent RID, linked when that emitter is adopted.
std::multimap<std::uint64_t, std::uint64_t> g_pta_sub_wait;

IdentityQuery g_tag_query;
std::vector<std::unique_ptr<StringName>> g_tag_group_names;
std::vector<std::unique_ptr<StringName>> g_tag_meta_names;
std::unordered_map<std::uint64_t, Identity> g_tag_early;  // meta-before-ready

std::unordered_map<std::uint64_t, FilterWatch> g_filter_watches;  // by instance id

std::vector<std::uint64_t> g_filter_changed;
std::unordered_set<std::uint64_t> g_filter_queued;

// (proxy, base, viewport) re-resolutions already made this stream, so a proxy the mirror still
// leaves unresolved is not re-pointed (and re-versioned) every frame. Main thread only.
std::set<std::array<std::uint64_t, 3>> g_reresolved;
}  // namespace rs_adopt_impl

}  // namespace rs
}  // namespace grc
