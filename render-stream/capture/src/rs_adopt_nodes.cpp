#include "rs_platform.h"
#include "rs_dev_paths.h"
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

namespace {
// ===================================================================== TAG1: item identity
//
// The node map's second user, and what one item's node
// says about itself. Main thread only (ObjectDB), in the frame callback.

// ID3 (ID-D3): a CanvasItem node's mouse_filter value -- get_mouse_filter_with_override() (raw
// get_mouse_filter() under the sabotage raw-filter), plus kHasPointBit when `read_has_point` and
// the node's script implements _has_point (else `*has_point` as given) -- or -1 when the node is
// not a Control.
std::int32_t control_filter(void *node, bool read_has_point, bool raw, bool *has_point) {
  void *control = as(node, g_mat_tags.control);
  if (control == nullptr) {
    return -1;
  }
  const std::int32_t filter = static_cast<std::int32_t>(
      get_int(raw ? kControlGetMouseFilter : kControlGetMouseFilterWithOverride, control));
  if (read_has_point) {
    static StringName *const has_point_name = new StringName("_has_point");  // never destroyed
    const GDExtensionConstTypePtr args[1] = {has_point_name->ptr()};
    std::uint8_t has = 0;
    ptrcall(kObjectHasMethod, control, args, &has);
    *has_point = has != 0;
  }
  return filter + (*has_point ? item_meta::kHasPointBit : 0);
}

void fill_map(void *node, void *canvas_item_tag) {
  void *item = as(node, canvas_item_tag);
  if (item != nullptr) {
    const std::uint64_t rid = get_rid(kItemGetCanvasItem, item);
    if (rid != 0) {
      g_item_nodes[rid] = static_cast<std::uint64_t>(get_int(kObjectGetInstanceId, item));
    }
  }
  const std::int64_t count = child_count(node);
  for (std::int64_t i = 0; i < count; ++i) {
    void *child = child_at(node, i);
    if (child != nullptr) {
      fill_map(child, canvas_item_tag);
    }
  }
}

std::string string_from(GDExtensionVariantType from, int ctor_index, const void *value) {
  alignas(8) unsigned char text[8] = {};
  const GDExtensionPtrConstructor ctor =
      g_iface.variant_get_ptr_constructor(GDEXTENSION_VARIANT_TYPE_STRING, ctor_index);
  if (ctor == nullptr) {
    return std::string();
  }
  const GDExtensionConstTypePtr args[1] = {value};
  ctor(text, args);
  std::string out = utf8_of(text);
  g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING)(text);
  (void)from;
  return out;
}

// A meta value: a String or StringName as itself, an int as its decimal string, else null.
bool meta_text(VariantSlot &v, std::string *out) {
  switch (v.type()) {
    case GDEXTENSION_VARIANT_TYPE_STRING: {
      alignas(8) unsigned char text[8] = {};
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING)(text, v.data);
      *out = utf8_of(text);
      g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING)(text);
      return true;
    }
    case GDEXTENSION_VARIANT_TYPE_STRING_NAME: {
      alignas(8) unsigned char name[8] = {};
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME)(name, v.data);
      *out = string_from(GDEXTENSION_VARIANT_TYPE_STRING_NAME, 2, name);  // String(StringName)
      g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME)(name);
      return true;
    }
    case GDEXTENSION_VARIANT_TYPE_INT: {
      std::int64_t value = 0;
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_INT)(&value, v.data);
      *out = std::to_string(value);
      return true;
    }
    default:
      return false;
  }
}

void resolve_node(void *node, Identity *out) {
  const IdentityQuery &q = g_tag_query;
  out->node = true;
  if ((q.fields & 1u) != 0) {  // class: Object.get_class
    out->field[0] = string_of(kObjectGetClass, node);
    out->has[0] = true;
  }
  if ((q.fields & 2u) != 0) {  // script: the attached script's resource path
    VariantSlot script;
    ptrcall(kObjectGetScript, node, nullptr, script.data);
    if (script.type() == GDEXTENSION_VARIANT_TYPE_OBJECT) {
      void *object = nullptr;
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT)(&object,
                                                                               script.data);
      if (object != nullptr) {
        out->field[1] = string_of(kResourceGetPath, object);
        out->has[1] = !out->field[1].empty();
      }
    }
  }
  if ((q.fields & (4u | 8u)) != 0) {
    // The instance root: the node itself when it has a scene file, else its owner.
    void *root = node;
    std::string scene = string_of(kNodeGetSceneFilePath, node);
    if (scene.empty()) {
      root = get_object(kNodeGetOwner, node);
      scene = root != nullptr ? string_of(kNodeGetSceneFilePath, root) : std::string();
    }
    if ((q.fields & 4u) != 0 && !scene.empty()) {
      out->field[2] = scene;
      out->has[2] = true;
    }
    if ((q.fields & 8u) != 0 && root != nullptr) {
      Builtin path(GDEXTENSION_VARIANT_TYPE_NODE_PATH);
      const std::uint8_t unique = 0;
      const GDExtensionConstTypePtr args[2] = {&node, &unique};
      ptrcall(kNodeGetPathTo, root, args, path.ptr());
      out->field[3] = string_from(GDEXTENSION_VARIANT_TYPE_NODE_PATH, 3, path.ptr());
      out->has[3] = true;
    }
  }
  if ((q.fields & item_meta::kV2Fields) != 0) {
    out->node_id = static_cast<std::uint64_t>(get_int(kObjectGetInstanceId, node));
  }
  if ((q.fields & item_meta::kInstanceId) != 0) {
    // ID3 (ID-D6): the node's own ObjectID. Sabotage instance-of-root: the instance root's.
    out->instance_id = out->node_id;
    if (q.instance_of_root && string_of(kNodeGetSceneFilePath, node).empty()) {
      void *owner = get_object(kNodeGetOwner, node);
      if (owner != nullptr) {
        out->instance_id = static_cast<std::uint64_t>(get_int(kObjectGetInstanceId, owner));
      }
    }
  }
  if ((q.fields & item_meta::kMouseFilter) != 0) {
    bool has_point = false;
    out->mouse_filter = control_filter(node, true, q.raw_filter, &has_point);
  }
  out->in_group.assign(g_tag_group_names.size(), false);
  for (std::size_t i = 0; i < g_tag_group_names.size(); ++i) {
    const GDExtensionConstTypePtr args[1] = {g_tag_group_names[i]->ptr()};
    std::uint8_t in = 0;
    ptrcall(kNodeIsInGroup, node, args, &in);
    out->in_group[i] = in != 0;
  }
  out->meta.assign(g_tag_meta_names.size(), {false, std::string()});
  for (std::size_t i = 0; i < g_tag_meta_names.size(); ++i) {
    const GDExtensionConstTypePtr has_args[1] = {g_tag_meta_names[i]->ptr()};
    std::uint8_t has = 0;
    ptrcall(kObjectHasMeta, node, has_args, &has);
    if (has == 0) {
      continue;  // get_meta without a default would print an error
    }
    VariantSlot fallback;
    VariantSlot value;
    const GDExtensionConstTypePtr args[2] = {g_tag_meta_names[i]->ptr(), fallback.data};
    ptrcall(kObjectGetMeta, node, args, value.data);
    out->meta[i].first = meta_text(value, &out->meta[i].second);
  }
}
}  // namespace

namespace rs_adopt_impl {
void tag_resolve_early(std::uint64_t rid) {
  void *node = node_of(rid);
  if (node != nullptr) {
    Identity identity;
    resolve_node(node, &identity);
    g_tag_early[rid] = std::move(identity);
  }
}
}  // namespace rs_adopt_impl

bool node_map_acquire_tag(std::string *error) {
  if (!adopt_binds_ready(error)) {
    return false;
  }
  if (g_tag_active.load(std::memory_order_seq_cst)) {
    return true;
  }
  g_mat_tags.resolve();
  void *tree = scene_tree();
  void *root = tree != nullptr ? get_object(kSceneTreeGetRoot, tree) : nullptr;
  if (root == nullptr) {
    if (error != nullptr) {
      *error = "no SceneTree root";
    }
    return false;
  }
  g_tag_active.store(true, std::memory_order_seq_cst);
  node_map_connect();
  {
    // §2.6 "Late join": the arm walker's visit fills the map before the first resolution.
    std::lock_guard<std::mutex> lock(g_node_mutex);
    fill_map(root, g_mat_tags.canvas_item);
  }
  return true;
}

void node_map_release_tag() {
  if (!g_tag_active.load(std::memory_order_seq_cst)) {
    return;
  }
  g_tag_active.store(false, std::memory_order_seq_cst);
  {
    std::lock_guard<std::mutex> lock(g_node_mutex);
    g_tag_entered.clear();
  }
  g_tag_early.clear();
  if (!g_res_active.load(std::memory_order_acquire) &&
      !g_node_route_live.load(std::memory_order_acquire)) {  // VS2: the node route still needs the map
    node_map_disconnect_now();
    std::lock_guard<std::mutex> lock(g_node_mutex);
    g_item_nodes.clear();
    g_tag_entered.clear();
  }
}

void tag_set_no_reentry(bool sabotage) { g_tag_no_reentry = sabotage; }

void tag_take_entered(std::unordered_set<std::uint64_t> *out) {
  out->clear();
  std::lock_guard<std::mutex> lock(g_node_mutex);
  out->swap(g_tag_entered);
}

void tag_set_query(const IdentityQuery &query, bool before_ready) {
  g_tag_before_ready = before_ready;
  g_tag_query = query;
  g_tag_group_names.clear();
  for (const std::string &name : query.groups) {
    g_tag_group_names.push_back(std::make_unique<StringName>(name.c_str()));
  }
  g_tag_meta_names.clear();
  for (const std::string &name : query.meta_keys) {
    g_tag_meta_names.push_back(std::make_unique<StringName>(name.c_str()));
  }
  g_tag_early.clear();
}

bool item_identity(std::uint64_t rid, Identity *out, bool reentry) {
  if (g_tag_before_ready) {
    const auto early = g_tag_early.find(rid);
    if (early != g_tag_early.end()) {
      *out = std::move(early->second);
      g_tag_early.erase(early);
      return true;
    }
  }
  void *node = node_of(rid);
  if (node == nullptr) {
    return false;
  }
  if (reentry) {
    std::uint8_t inside = 0;
    ptrcall(kNodeIsInsideTree, node, nullptr, &inside);
    if (inside == 0) {
      return false;  // detached again while still alive: preserve the held identity
    }
  }
  resolve_node(node, out);
  return true;
}

void tag_prune_map() { node_map_prune(); }

namespace {
// ===================================================================== ID3: the mouse_filter watch

std::mutex g_filter_mutex;                                          // guards the two below

std::atomic<bool> g_filter_on{false};
std::atomic<std::uint64_t> g_filter_calls_off{0};

void filter_changed_call(void *userdata, const GDExtensionConstVariantPtr * /*args*/,
                         GDExtensionInt /*count*/, GDExtensionVariantPtr /*ret*/,
                         GDExtensionCallError *error) {
  if (error != nullptr) {
    error->error = GDEXTENSION_CALL_OK;
  }
  if (!g_filter_on.load(std::memory_order_acquire)) {
    g_filter_calls_off.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const std::uint64_t rid = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(userdata));
  std::lock_guard<std::mutex> lock(g_filter_mutex);
  if (g_filter_queued.insert(rid).second) {
    g_filter_changed.push_back(rid);
  }
}

void destroy_callable(unsigned char *callable) {
  g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_CALLABLE)(callable);
}

StringName &property_list_changed_name() {
  static StringName *const name = new StringName("property_list_changed");  // never destroyed
  return *name;
}
}  // namespace

bool filter_watch(std::uint64_t instance_id, std::uint64_t rid) {
  if (!g_iface.callable_custom_create2) return false;
  if (g_filter_watches.find(instance_id) != g_filter_watches.end()) {
    return true;
  }
  void *node = as(g_iface.object_get_instance_from_id(instance_id), g_mat_tags.control);
  if (node == nullptr) {
    return false;
  }
  FilterWatch watch;
  watch.rid = rid;
  GDExtensionCallableCustomInfo2 info;
  std::memset(&info, 0, sizeof(info));
  info.callable_userdata = reinterpret_cast<void *>(static_cast<std::uintptr_t>(rid));
  info.token = g_iface.library;
  info.call_func = &filter_changed_call;
  g_iface.callable_custom_create2(watch.callable, &info);
  const std::int64_t flags = 0;
  const GDExtensionConstTypePtr args[3] = {property_list_changed_name().ptr(), watch.callable,
                                           &flags};
  std::int64_t result = -1;
  ptrcall(kObjectConnect, node, args, &result);
  if (result != 0) {
    destroy_callable(watch.callable);
    return false;
  }
  g_filter_on.store(true, std::memory_order_release);
  g_filter_watches.emplace(instance_id, watch);
  return true;
}

void filter_forget(std::uint64_t instance_id) {
  const auto it = g_filter_watches.find(instance_id);
  if (it != g_filter_watches.end()) {
    destroy_callable(it->second.callable);
    g_filter_watches.erase(it);
  }
}

void filter_take_changed(std::vector<std::uint64_t> *out) {
  out->clear();
  std::lock_guard<std::mutex> lock(g_filter_mutex);
  out->swap(g_filter_changed);
  g_filter_queued.clear();
}

bool filter_read(std::uint64_t instance_id, bool read_has_point, bool raw, std::int32_t *value,
                 bool *has_point) {
  void *node = g_iface.object_get_instance_from_id(instance_id);
  if (node == nullptr) {
    return false;
  }
  *value = control_filter(node, read_has_point, raw, has_point);
  return *value >= 0;
}

std::size_t filter_unwatch_all(bool leak) {
  g_filter_on.store(false, std::memory_order_release);
  std::size_t undone = 0;
  for (auto &entry : g_filter_watches) {
    void *node = leak || g_root_finalized ? nullptr
                                        : g_iface.object_get_instance_from_id(entry.first);
    if (node != nullptr) {
      const GDExtensionConstTypePtr args[2] = {property_list_changed_name().ptr(),
                                               entry.second.callable};
      ptrcall(kObjectDisconnect, node, args, nullptr);
      ++undone;
    }
    destroy_callable(entry.second.callable);
  }
  g_filter_watches.clear();
  std::lock_guard<std::mutex> lock(g_filter_mutex);
  g_filter_changed.clear();
  g_filter_queued.clear();
  return undone;
}

std::size_t filter_watch_count() { return g_filter_watches.size(); }

std::uint64_t filter_calls_while_off() {
  return g_filter_calls_off.load(std::memory_order_relaxed);
}

std::size_t adopt_held() {
  std::size_t n = 0;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    n += g_refusal_records.size() + g_warm.size() + g_reload_sources.size() + g_reload_entries.size() + g_refused.size();
  }
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    n += g_stage_queue.size() + g_stage_pending.size();
  }
  {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    n += g_queue.size() + g_queued.size();
  }
  {
    std::lock_guard<std::mutex> lock(g_pta_mutex);
    n += g_pta_sub_wait.size();
  }
  n += g_mat_refused_items.size() + g_mat_refused_shaders.size() + g_cim_synthetic.size() +
       g_walk_material_items.size();
  if (!g_tag_active.load(std::memory_order_seq_cst)) {
    std::lock_guard<std::mutex> lock(g_node_mutex);
    n += g_item_nodes.size() + g_tag_entered.size();
  }
  return n;
}

void adopt_process_reset() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_census = Census();
  g_census_walk = CensusWalk();
  g_census_wanted.store(false, std::memory_order_relaxed);
#ifdef GRC_ADOPT_TEST
  // Fake interfaces can replace builtins between fixtures.
  g_array_size = nullptr;
  for (int i = kLoaderExtensions; i <= kDirNavigational; ++i) g_bind[i] = nullptr;
  g_binds_resolved = false;
#endif
}

std::size_t adopt_release() {
  const std::size_t n = adopt_held();
  stage_end();
  RidMap<std::unique_ptr<RefSlot>> dropped;
  RidMap<WarmEntry> dropped_warm;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    std::swap(dropped_warm, g_warm);
    warm_reset_locked();
    std::swap(dropped, g_reload_sources);
    std::vector<ReloadEntry>().swap(g_reload_entries);
    g_reload_stats = ReloadStats();
    g_reload_entries_dropped = 0;
    g_texture_proofs.clear();
    g_canvas_resource_rids.clear();
    g_texture_draw_items.clear();
    g_refused = RidMap<Refusal>();
    g_refused_textures.store(0, std::memory_order_release);
    std::vector<RefusalRecord>().swap(g_refusal_records);
    g_refusal_records_dropped = 0;
    g_refusal_counts = RefusalCounts();
  }
  {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    std::vector<std::pair<std::uint64_t, RefKind>>().swap(g_queue);
    g_queued = RidMap<std::uint8_t>();
    g_queue_nonempty.store(false, std::memory_order_release);
  }
  {
    std::lock_guard<std::mutex> lock(g_pta_mutex);
    g_pta_stats = EmitterAdoptStats();
    g_pta_sub_wait.clear();
  }
  g_mat_refused_items.clear();
  g_mat_refused_shaders.clear();
  g_cim_synthetic.clear();
  std::vector<std::uint64_t>().swap(g_walk_material_items);
  if (!g_tag_active.load(std::memory_order_seq_cst)) {
    std::lock_guard<std::mutex> lock(g_node_mutex);
    std::unordered_map<std::uint64_t, std::uint64_t>().swap(g_item_nodes);
    std::unordered_set<std::uint64_t>().swap(g_tag_entered);
  }
  return n;
}

namespace {
// ===================================================================== VS2: the node route
//
// viewport-surfaces-design.md Q3b(3). A scene ViewportTexture's proxy is re-pointed with a base the
// dummy renderer returns as RID() and no call names its viewport, so the hooks leave it
// `proxy-unresolved`. The first frame a live item's command names such a proxy, the item's node is
// asked: its Object-typed properties holding a Resource are read (Object.get_property_list /
// Object.get), and one level deeper for each such Resource (an AtlasTexture's atlas, a
// ShaderMaterial's `shader_parameter/*` uniforms, a CanvasTexture's channels, a StyleBoxTexture's
// texture, a theme override's style box), for a ViewportTexture whose get_rid() is the proxy; its
// local scene's get_node_or_null(viewport_path) is the Viewport. A ViewportTexture with no local
// scene or path is skipped before get_rid() (which would mint a placeholder proxy for one never
// set up). Main thread; every bind is kVpBinds' (hash-pinned).

void *g_vt_tag = nullptr;
void *g_resource_tag = nullptr;
void *g_viewport_tag = nullptr;

// Before the node route (rendered late leg, design Q3b(2)): a proxy re-pointed after the arm to a
// pre-arm texture the mirror never adopted (AnimatedTexture's frame switch names an image nothing
// drew yet) is unresolved in the mirror, where a born capture knows the image and binds it. Its
// current registry record (kept by the update hook) names the base: a placeholder is adopted as
// such, a render target names its viewport, a plain texture is materialized; the proxy is then
// re-resolved with hook_texture_proxy_update's taps. Returns the proxies re-resolved.
std::size_t reresolve_from_registry(Mirror &mirror,
                                    const std::vector<Mirror::UnresolvedProxyUse> &uses,
                                    std::uint64_t frame) {
  if (!rs::registry_on()) return 0;
  std::size_t count = 0;
  std::set<std::uint64_t> done;
  for (const auto &use : uses) {
    if (!done.insert(use.proxy).second) continue;
    rs::RegistryProxy rec;
    if (!rs::registry_proxy(use.proxy, &rec)) continue;
    std::uint64_t base = rec.base, viewport = rec.viewport, rt_viewport = 0;
    bool ready = viewport != 0;
    if (!ready && base != 0 && render_target_viewport(base, &rt_viewport)) {
      viewport = rt_viewport;
      base = 0;
      ready = true;
    } else if (!ready && base != 0 && !rs::registry_proxy(base, nullptr)) {
      rs::RegistryKind kind = rs::RegistryKind::Texture2d;
      if (!mirror.knows_texture(base)) {
        // Lean detach releases readable image entries. The retained proxy still supplies its
        // exact next-frame RID, so an unregistered image must reach the rendered getter too.
        if (rs::registry_lookup(base, &kind) && kind == rs::RegistryKind::TexturePlaceholder) {
          hooks_adopt_placeholder(base, frame);
        } else {
          materialize(base, RefKind::Texture);  // gated as every reference is (GRC_ADOPT=arm)
        }
      }
      ready = mirror.knows_texture(base);
    }
    if (!ready || !g_reresolved.insert({use.proxy, base, viewport}).second) continue;
    hooks_reresolve_proxy(use.proxy, base, viewport, frame);
    ++count;
  }
  return count;
}

// `object`'s viewport RID when it is a ViewportTexture whose proxy is `proxy` and whose scene path
// resolves to a Viewport; 0 otherwise (and *matched false).
std::uint64_t viewport_texture_target(void *object, std::uint64_t proxy, bool *matched) {
  *matched = false;
  void *vt = as(object, g_vt_tag);
  if (vt == nullptr) {
    return 0;
  }
  void *scene = nullptr;
  vp_ptrcall(kVpResourceGetLocalScene, vt, nullptr, &scene);
  if (scene == nullptr) {
    return 0;
  }
  Builtin path(GDEXTENSION_VARIANT_TYPE_NODE_PATH);
  vp_ptrcall(kVpVtGetViewportPath, vt, nullptr, path.ptr());
  const GDExtensionConstTypePtr args[1] = {path.ptr()};
  void *node = nullptr;
  vp_ptrcall(kVpNodeGetNodeOrNull, scene, args, &node);
  void *vp = as(node, g_viewport_tag);
  if (vp == nullptr) {
    return 0;  // an empty or broken path: the texture cannot be this frame's viewport
  }
  if (get_rid(kResourceGetRid, vt) != proxy) {
    return 0;
  }
  *matched = true;
  return get_rid(kViewportGetViewportRid, vp);
}

// Walks `object`'s Object-typed properties (Resources only, never Nodes) for the ViewportTexture
// of `proxy`, descending `depth` more Resource levels. `seen` bounds the work and breaks cycles.
std::uint64_t search_properties(void *object, std::uint64_t proxy, int depth,
                                std::unordered_set<void *> *seen, bool *matched) {
  Builtin list(GDEXTENSION_VARIANT_TYPE_ARRAY);
  vp_ptrcall(kVpObjectGetPropertyList, object, nullptr, list.ptr());
  const std::int64_t n = array_size(list.ptr());
  std::vector<std::string> names;
  for (std::int64_t i = 0; i < n; ++i) {
    void *entry = g_iface.array_operator_index_const(list.ptr(), i);
    if (entry == nullptr || g_iface.variant_get_type(entry) != GDEXTENSION_VARIANT_TYPE_DICTIONARY) {
      continue;
    }
    Builtin dict(GDEXTENSION_VARIANT_TYPE_DICTIONARY);
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_DICTIONARY)(dict.ptr(), entry);
    VariantSlot type;
    dict_get(dict.ptr(), "type", &type);
    std::int64_t t = 0;
    if (!variant_as(&type, GDEXTENSION_VARIANT_TYPE_INT, &t) ||
        t != GDEXTENSION_VARIANT_TYPE_OBJECT) {
      continue;
    }
    VariantSlot name;
    dict_get(dict.ptr(), "name", &name);
    if (name.type() == GDEXTENSION_VARIANT_TYPE_STRING) {
      Builtin text(GDEXTENSION_VARIANT_TYPE_STRING);
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING)(text.ptr(), name.data);
      std::string utf8 = utf8_of(text.ptr());
      // `script` and `theme` hold no draw texture and a Theme's property list is every item.
      if (!utf8.empty() && utf8 != "script" && utf8 != "theme") names.push_back(std::move(utf8));
    }
  }
  std::vector<std::pair<std::unique_ptr<VariantSlot>, void *>> deeper;
  for (const std::string &utf8 : names) {
    if (seen->size() >= 512) break;
    StringName key(utf8.c_str());
    const GDExtensionConstTypePtr args[1] = {key.ptr()};
    auto value = std::make_unique<VariantSlot>();
    vp_ptrcall(kVpObjectGet, object, args, value->data);
    if (value->type() != GDEXTENSION_VARIANT_TYPE_OBJECT) continue;
    void *child = nullptr;
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT)(&child, value->data);
    if (as(child, g_resource_tag) == nullptr || !seen->insert(child).second) continue;
    const std::uint64_t vp = viewport_texture_target(child, proxy, matched);
    if (*matched) return vp;
    if (depth > 0) deeper.emplace_back(std::move(value), child);
  }
  for (auto &d : deeper) {
    const std::uint64_t vp = search_properties(d.second, proxy, depth - 1, seen, matched);
    if (*matched) return vp;
  }
  return 0;
}
}  // namespace

void adopt_set_viewports_live(bool live, bool particle_nodes) {
  g_vp_live.store(live, std::memory_order_seq_cst);
  g_node_route_live.store(live || particle_nodes, std::memory_order_seq_cst);
  if (!live && !particle_nodes) {
    g_reresolved.clear();
    if (!g_res_active.load(std::memory_order_seq_cst) &&
        !g_tag_active.load(std::memory_order_seq_cst)) {
      // The node route was the map's only user: node_added and the map go with it.
      node_map_disconnect_now();
      std::lock_guard<std::mutex> lock(g_node_mutex);
      g_item_nodes.clear();
      g_tag_entered.clear();
    }
    return;
  }
  g_vp_main = std::this_thread::get_id();
  std::string missing;
  if (!adopt_binds_ready(&missing)) {
    return;  // the arm refuses adopt-unavailable; a born stream's node route stays a no-op
  }
  g_reresolved.clear();
  g_mat_tags.resolve();
  g_vt_tag = Tags::tag("ViewportTexture");
  g_resource_tag = Tags::tag("Resource");
  g_viewport_tag = Tags::tag("Viewport");
  const bool fresh = !g_node_added_connected;
  node_map_connect();
  if (live && fresh && g_node_added_connected) {
    // Items already in the tree (a stream started after its scene, no arm walk to fill the map).
    void *tree = scene_tree();
    void *root = tree != nullptr ? get_object(kSceneTreeGetRoot, tree) : nullptr;
    if (root != nullptr) {
      std::lock_guard<std::mutex> lock(g_node_mutex);
      fill_map(root, g_mat_tags.canvas_item);
    }
  }
}

std::size_t resolve_unresolved_proxies(std::uint64_t frame) {
  if (!g_vp_live.load(std::memory_order_acquire) || !g_vp_binds_resolved || !g_binds_resolved ||
      g_vt_tag == nullptr || std::this_thread::get_id() != g_vp_main || !mirror_enabled()) {
    return 0;
  }
  Mirror &mirror = mirror_instance();
  std::vector<Mirror::UnresolvedProxyUse> uses = mirror.unresolved_proxy_uses();
  if (uses.empty()) {
    return 0;
  }
  const std::uint64_t t0 = now_ns();
  const std::size_t reresolved = reresolve_from_registry(mirror, uses, frame);
  if (reresolved != 0) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_res_stats.proxies_reresolved += static_cast<std::uint32_t>(reresolved);
    uses = mirror.still_unresolved(std::move(uses));
  }
  const char *sabotage = GRC_TEST_SWITCH("GRC_VIEWPORT_SABOTAGE");
  if (uses.empty() || (sabotage != nullptr && std::strcmp(sabotage, "no-node-route") == 0)) {
    return 0;
  }
  // proxy -> its items, in first-seen order
  std::vector<std::pair<std::uint64_t, std::vector<std::uint64_t>>> by_proxy;
  for (const auto &use : uses) {
    if (use.item == 0) continue;  // a parameter or diffuse consumer: no node to search; a later
                                  // consumer event with an item routes it
    auto it = std::find_if(by_proxy.begin(), by_proxy.end(),
                           [&](const auto &p) { return p.first == use.proxy; });
    if (it == by_proxy.end()) {
      by_proxy.push_back({use.proxy, {use.item}});
    } else if (std::find(it->second.begin(), it->second.end(), use.item) == it->second.end()) {
      it->second.push_back(use.item);
    }
  }
  std::size_t bound = 0, missed = 0, items = 0;
  for (const auto &entry : by_proxy) {
    std::uint64_t viewport = 0;
    bool matched = false;
    for (std::uint64_t item_rid : entry.second) {
      void *item = node_of(item_rid);
      if (item == nullptr) continue;
      ++items;
      std::unordered_set<void *> seen;
      viewport = search_properties(item, entry.first, 1, &seen, &matched);
      if (matched) break;
    }
    hooks_proxy_node_route_result(entry.first, matched ? viewport : 0, frame);
    if (matched && viewport != 0) ++bound;
    else ++missed;
  }
  const std::uint64_t ns = now_ns() - t0;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  ++g_res_stats.node_route_passes;
  g_res_stats.node_route_items += static_cast<std::uint32_t>(items);
  g_res_stats.node_route_bound += static_cast<std::uint32_t>(bound);
  g_res_stats.node_route_missed += static_cast<std::uint32_t>(missed);
  g_res_stats.node_route_ns += ns;
  return bound;
}

}  // namespace rs
}  // namespace grc
