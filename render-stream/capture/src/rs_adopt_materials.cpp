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

// ===================================================================== G8m: materials, shaders
//
//  and rs_adopt.h. Everything below runs on the main thread (at arm
// and in the frame callback, before the transaction is formed), never under a hook lock: the
// hooks_adopt_* calls take the hooks' own locks. The node map is the one structure another thread
// (a node_added emitted off the main thread) may write; g_node_mutex guards it.

// FOG-U: the kind and component count of a GLSL scalar/vector type (sampler/matrix/other -> None).
void uniform_type(const std::string &type, UniformDecl *decl) {
  const bool vec = type.rfind("vec", 0) == 0 || type.rfind("ivec", 0) == 0 ||
                   type.rfind("uvec", 0) == 0 || type.rfind("bvec", 0) == 0;
  if (vec && type.size() >= 4) {
    const char c = type[type.size() - 1];
    decl->kind = UniformDecl::Kind::Vector;
    decl->components = c >= '2' && c <= '4' ? c - '0' : 0;
    if (decl->components == 0) decl->kind = UniformDecl::Kind::None;
    return;
  }
  if (type == "float") {
    decl->kind = UniformDecl::Kind::Float;
    decl->components = 1;
  } else if (type == "int" || type == "uint") {
    decl->kind = UniformDecl::Kind::Int;
    decl->components = 1;
  } else if (type == "bool") {
    decl->kind = UniformDecl::Kind::Bool;
    decl->components = 1;
  } else {
    decl->kind = UniformDecl::Kind::None;
    decl->components = 0;
  }
}

// FOG-U: whether `token` starts a numeric literal (the tokenizer keeps digits and dots together).
bool uniform_number(const std::string &token) {
  if (token.empty()) return false;
  const char c = token[0];
  return c == '.' || (c >= '0' && c <= '9');
}

// FOG-U: the default literal of a declaration, from tokens[j] (just after `=`) up to `;` or `:`.
void uniform_default(UniformDecl *decl, const std::vector<std::string> &tokens, std::size_t j) {
  if (j >= tokens.size() || decl->components <= 0) return;
  if (tokens[j] == "true" || tokens[j] == "false") {
    decl->has_default = true;
    decl->default_[0] = tokens[j] == "true" ? 1.0f : 0.0f;
    return;
  }
  // A `vecN(...)` / `ivecN(...)` constructor: one number splats, N numbers fill.
  const bool ctor = tokens[j].rfind("vec", 0) == 0 || tokens[j].rfind("ivec", 0) == 0 ||
                    tokens[j].rfind("uvec", 0) == 0 || tokens[j].rfind("bvec", 0) == 0;
  if (ctor && j + 1 < tokens.size() && tokens[j + 1] == "(") {
    std::vector<float> nums;
    for (std::size_t p = j + 2; p < tokens.size() && tokens[p] != ")" && tokens[p] != ";" &&
                              tokens[p] != ":";
         ++p) {
      if (uniform_number(tokens[p])) nums.push_back(std::strtof(tokens[p].c_str(), nullptr));
    }
    if (nums.empty()) return;
    decl->has_default = true;
    for (std::int32_t c = 0; c < decl->components; ++c) {
      decl->default_[c] = nums.size() == 1 ? nums[0] : nums[static_cast<std::size_t>(c) % nums.size()];
    }
    return;
  }
  if (uniform_number(tokens[j])) {
    decl->has_default = true;
    const float v = std::strtof(tokens[j].c_str(), nullptr);
    for (int c = 0; c < 4; ++c) decl->default_[c] = v;
  }
}

std::vector<UniformDecl> scan_uniforms(const std::string &code) {
  std::vector<UniformDecl> out;
  std::vector<std::string> tokens;
  const std::size_t n = code.size();
  std::size_t i = 0;
  const auto ident_start = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  };
  const auto ident_char = [&](char c) { return ident_start(c) || (c >= '0' && c <= '9'); };
  while (i < n) {
    const char c = code[i];
    if (c == '/' && i + 1 < n && code[i + 1] == '/') {
      while (i < n && code[i] != '\n') ++i;
      continue;
    }
    if (c == '/' && i + 1 < n && code[i + 1] == '*') {
      const std::size_t end = code.find("*/", i + 2);
      i = end == std::string::npos ? n : end + 2;
      continue;
    }
    if (ident_start(c)) {
      std::size_t j = i + 1;
      while (j < n && ident_char(code[j])) ++j;
      tokens.push_back(code.substr(i, j - i));
      i = j;
      continue;
    }
    // FOG-U: keep a numeric literal (digits and dots) as one token, so `0.0`/`1.0` parse as a
    // single default rather than `0`, `.`, `0`.
    if ((c >= '0' && c <= '9') || (c == '.' && i + 1 < n && code[i + 1] >= '0' && code[i + 1] <= '9')) {
      std::size_t j = i;
      while (j < n && ((code[j] >= '0' && code[j] <= '9') || code[j] == '.')) ++j;
      tokens.push_back(code.substr(i, j - i));
      i = j;
      continue;
    }
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
      tokens.push_back(std::string(1, c));
    }
    ++i;
  }
  for (std::size_t k = 0; k < tokens.size(); ++k) {
    if (tokens[k] != "uniform") continue;
    if (k > 0 && (tokens[k - 1] == "instance" || tokens[k - 1] == "global")) continue;
    std::size_t t = k + 1;
    if (t < tokens.size() &&
        (tokens[t] == "lowp" || tokens[t] == "mediump" || tokens[t] == "highp")) {
      ++t;
    }
    if (t + 1 >= tokens.size() || !ident_start(tokens[t][0]) || !ident_start(tokens[t + 1][0])) {
      continue;
    }
    UniformDecl decl;
    decl.name = tokens[t + 1];
    const std::string &type = tokens[t];
    decl.sampler = type.rfind("sampler", 0) == 0 || type.rfind("isampler", 0) == 0 ||
                   type.rfind("usampler", 0) == 0;
    uniform_type(type, &decl);
    std::size_t j = t + 2;
    if (j < tokens.size() && tokens[j] == "[") {  // an array: no default parsed
      while (j < tokens.size() && tokens[j] != "]") ++j;
      if (j < tokens.size()) ++j;
    } else if (j < tokens.size() && tokens[j] == "=") {
      uniform_default(&decl, tokens, j + 1);
    }
    out.push_back(std::move(decl));
  }
  return out;
}

static bool has_directive(const std::string &code, const std::string &prefix) {
  std::size_t line = 0;
  while (line < code.size()) {
    std::size_t p = line;
    while (p < code.size() && (code[p] == ' ' || code[p] == '\t')) ++p;
    if (code.compare(p, prefix.size(), prefix) == 0) {
      return true;
    }
    const std::size_t next = code.find('\n', line);
    if (next == std::string::npos) break;
    line = next + 1;
  }
  return false;
}

bool has_include_directive(const std::string &code) { return has_directive(code, "#include"); }

const char *adopt_material_sabotage_name(AdoptMaterialSabotage s) {
  switch (s) {
  case AdoptMaterialSabotage::RawShaderCode: return "adopt-raw-shader-code";
  case AdoptMaterialSabotage::SkipParams: return "adopt-skip-params";
  case AdoptMaterialSabotage::None: break;
  }
  return "none";
}

namespace {
std::atomic<int> g_mat_sabotage{0};
std::mutex g_mat_mutex;  // the stats
AdoptMaterialStats g_mat_stats;

constexpr std::uint64_t kSyntheticShader = 1ull << 63;
std::size_t g_node_prune_at = 4096;

// The node_added callable (one per process; connected for a stream's lifetime).
alignas(8) unsigned char g_node_added_callable[16] = {};
bool g_node_added_made = false;

std::uint64_t g_node_added_tree = 0;  // the SceneTree's instance id
int g_node_added_userdata = 0;

AdoptMaterialSabotage mat_sabotage() {
  return static_cast<AdoptMaterialSabotage>(g_mat_sabotage.load(std::memory_order_acquire));
}

template <typename F>
void mat_stat(F f) {
  std::lock_guard<std::mutex> lock(g_mat_mutex);
  f(g_mat_stats);
}

std::mutex g_descriptor_mutex;
std::uint64_t g_descriptor_epoch = 0;

bool replay_shader_descriptor(std::uint64_t rid) {
  ShaderDescriptor descriptor;
  {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    const auto it = g_shader_descriptors.find(rid);
    if (it == g_shader_descriptors.end()) return false;
    descriptor = it->second;
  }
  const bool adopted = descriptor.refused
      ? hooks_adopt_shader_refused(rid, rs2::ShaderReason::ShaderAdoptInclude)
      : hooks_adopt_shader(rid, descriptor.code);
  if (adopted) {
    mat_stat([&](AdoptMaterialStats &stats) {
      ++stats.shaders;
      if (descriptor.refused) ++stats.shaders_include_refused;
    });
    for (const auto &d : descriptor.defaults) {
      hooks_adopt_default_texture(rid, d.texture.name, d.texture.texture, d.texture.index, d.proof);
      mat_stat([](AdoptMaterialStats &stats) { ++stats.default_textures; });
    }
  }
  return mirror_instance().knows_shader(rid);
}

// Never hold the descriptor mutex through an engine call or Variant destruction. An intervening
// hook advances the epoch, so a read that raced a setter cannot install a stale cached value.
template <typename Read>
std::vector<std::shared_ptr<VariantSlot>> material_values(
    std::uint64_t rid, std::uint64_t shader, const std::vector<std::string> &names, Read read) {
  MaterialValues snapshot;
  std::uint64_t epoch;
  {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    epoch = g_descriptor_epoch;
    const auto it = g_material_values.find(rid);
    if (it != g_material_values.end() && it->second.shader == shader && it->second.names == names)
      snapshot = it->second;
  }
  if (snapshot.values.size() != names.size()) snapshot.values.resize(names.size());
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (!snapshot.values[i] || snapshot.dirty.count(names[i])) snapshot.values[i] = read(names[i]);
  }
  snapshot.shader = shader;
  snapshot.names = names;
  snapshot.dirty.clear();
  MaterialValues dropped;
  {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    if (epoch == g_descriptor_epoch) {
      auto &cached = g_material_values[rid];
      dropped = std::move(cached);
      cached = snapshot;
    }
  }
  return snapshot.values;
}

void adopt_instance_params(std::uint64_t item);  // G8m, below

// The RS filter/repeat an item's RS state holds (CanvasItem::_refresh_texture_filter_cache,
// canvas_item.cpp:1585-1599, :1639-1661): the scene enum's PARENT_NODE (0) inherits the parent
// item's resolved value (recursively), or the RS Default (0) without a parent item. A top-level
// item has no parent item (get_parent_item, canvas_item.cpp:547), exactly as the walk's
// effective_parent threads parent_filter / parent_repeat.
std::int32_t resolved_cache(void *item, BindId getter) {
  const std::int32_t raw = static_cast<std::int32_t>(get_int(getter, item));
  if (raw != 0 || get_bool(kItemIsTopLevel, item)) {
    return raw;
  }
  void *parent_node = get_object(kNodeGetParent, item);
  void *parent_item = parent_node != nullptr ? as(parent_node, g_item_tags.canvas_item) : nullptr;
  return parent_item != nullptr ? resolved_cache(parent_item, getter) : 0;
}

// LATE-RES (fidelity gap #5): a pre-arm CanvasItem whose RID the mirror does not know (its
// canvas_item_create happened before the arm, while the node was pooled or otherwise out of the
// tree) is adopted at its first node_added after the arm. The node is read by the walk's own
// read_item and applied by apply_adopt_plan's own apply_adopted_item, so a pooled node that
// enters the tree after the arm draws like one the walk adopted (node-class extras included).
// The item's parent arrives from the tree (get_parent), not from a walk thread: the enter-tree
// set_parent already fired before node_added (canvas_item.cpp:237-289) and, naming an unknown
// RID, was dropped under the unknown-item policy. Main thread only. Returns false when the
// mirror already knew the RID. [[maybe_unused]]: its only call is from node_added_call, which
// GCC sees as merely address-taken (the node map's callable), so it reports the otherwise-called
// helper as unused.
[[maybe_unused]] bool adopt_item_node(void *item, std::uint64_t rid, std::uint64_t frame) {
  Mirror &mirror = mirror_instance();
  if (mirror.knows_item(rid)) {
    return false;
  }
  if (g_item_tags.canvas_item == nullptr) {
    g_item_tags.resolve();
  }
  void *parent_node = get_object(kNodeGetParent, item);
  void *parent_item = parent_node != nullptr ? as(parent_node, g_item_tags.canvas_item) : nullptr;
  const std::int32_t parent_filter =
      parent_item != nullptr ? resolved_cache(parent_item, kItemGetTextureFilter) : 0;
  const std::int32_t parent_repeat =
      parent_item != nullptr ? resolved_cache(parent_item, kItemGetTextureRepeat) : 0;
  AdoptedItem a = read_item(item, item, parent_item, parent_filter, parent_repeat, g_item_tags,
                            g_item_read);
  a.rid = rid;
  AdoptStats stats;
  apply_adopted_item(mirror, a, AdoptSabotage::None, frame, &stats);
  if ((a.material != 0 || a.use_parent_material) &&
      mat_sabotage() != AdoptMaterialSabotage::SkipParams) {
    adopt_instance_params(rid);  // as adopt_materials_at_arm does for the walk's material items
  }
  return true;
}

void record_node_added(void *object);

void node_added_call(void * /*userdata*/, const GDExtensionConstVariantPtr *args,
                     GDExtensionInt count, GDExtensionVariantPtr /*ret*/,
                     GDExtensionCallError *error) {
  if (error != nullptr) {
    error->error = GDEXTENSION_CALL_OK;
  }
  OffmainGuard inflight;
  if (hooks_offmain_standby()) return;
  // Live viewports and particle programs also need the map without adoption or tags.
  if (g_root_finalized || count < 1 || args == nullptr ||
      !(g_res_active.load(std::memory_order_seq_cst) ||
        g_tag_active.load(std::memory_order_seq_cst) ||
        g_node_route_live.load(std::memory_order_seq_cst)) ||
      g_iface.variant_get_type(const_cast<GDExtensionVariantPtr>(args[0])) !=
          GDEXTENSION_VARIANT_TYPE_OBJECT) {
    return;
  }
  void *object = nullptr;
  g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT)(
      &object, const_cast<GDExtensionVariantPtr>(args[0]));
  record_node_added(object);
}

void record_node_added(void *object) {
  void *item = as(object, g_mat_tags.canvas_item);
  if (item == nullptr) {
    return;
  }
  const std::uint64_t rid = get_rid(kItemGetCanvasItem, item);
  const std::uint64_t id = static_cast<std::uint64_t>(get_int(kObjectGetInstanceId, item));
  if (rid == 0) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(g_node_mutex);
    g_item_nodes[rid] = id;
    if (g_tag_active.load(std::memory_order_seq_cst) && !g_tag_no_reentry) {
      g_tag_entered.insert(rid);
    }
  }
  // LATE-RES (gap #5): a pre-arm item not in the tree at arm (a pooled node) is adopted at its
  // first node_added after the arm, so its enter-tree and draw calls land on a known item.
  if (g_res_active.load(std::memory_order_seq_cst) && mirror_enabled() &&
      fault() != AdoptFault::NoResources && std::this_thread::get_id() == g_res_main &&
      adopt_item_node(item, rid, hooks_current_frame())) {
    mat_stat([](AdoptMaterialStats &s) { ++s.items_adopted; });
  }
  if (g_tag_before_ready && g_tag_active.load(std::memory_order_seq_cst)) {
    tag_resolve_early(rid);  // sabotage meta-before-ready: the identity before the node's _ready
  }
  if (g_res_active.load(std::memory_order_seq_cst) ||
      g_tag_active.load(std::memory_order_seq_cst)) {
    mat_stat([](AdoptMaterialStats &s) { ++s.nodes_added; });
  }
}
}  // namespace

void adopt_node_added(void *node) {
  OffmainGuard inflight;
  if (hooks_offmain_standby() || g_root_finalized || !node ||
      !(g_res_active.load(std::memory_order_seq_cst) || g_tag_active.load(std::memory_order_seq_cst) ||
        g_vp_live.load(std::memory_order_seq_cst))) return;
  record_node_added(node);
}

namespace rs_adopt_impl {
void node_map_connect() {
  void *tree = scene_tree();
  if (tree == nullptr || g_node_added_connected) {  // TAG1: adoption and TAG share one connection
    return;
  }
  ObjectCallable plain(g_callback_target, "_rs_node_added");
  if (g_iface.object_callbacks) {
    if (!plain.ptr()) return;
  } else if (!g_node_added_made) {
    GDExtensionCallableCustomInfo2 info;
    std::memset(&info, 0, sizeof(info));
    info.callable_userdata = &g_node_added_userdata;
    info.token = g_iface.library;
    info.call_func = &node_added_call;
    g_iface.callable_custom_create2(g_node_added_callable, &info);
    g_node_added_made = true;
  }
  StringName signal("node_added");
  const std::int64_t flags = 0;
  const void *callback = g_iface.object_callbacks ? plain.ptr() : g_node_added_callable;
  const GDExtensionConstTypePtr args[3] = {signal.ptr(), callback, &flags};
  std::int64_t result = -1;
  ptrcall(kObjectConnect, tree, args, &result);
  g_node_added_connected = result == 0;
  g_node_added_tree = static_cast<std::uint64_t>(get_int(kObjectGetInstanceId, tree));
  mat_stat([](AdoptMaterialStats &s) { s.node_map_connected = g_node_added_connected; });
}

// The adopted (or node_added) CanvasItem node of `item_rid`, null when the map has none or the
// node is gone.
void *node_of(std::uint64_t item_rid) {
  std::uint64_t id = 0;
  {
    std::lock_guard<std::mutex> lock(g_node_mutex);
    const auto it = g_item_nodes.find(item_rid);
    if (it != g_item_nodes.end()) {
      id = it->second;
    }
  }
  if (id == 0) {
    return nullptr;
  }
  void *item = as(g_iface.object_get_instance_from_id(id), g_mat_tags.canvas_item);
  return item != nullptr && get_rid(kItemGetCanvasItem, item) == item_rid ? item : nullptr;
}

// Drops the map's dead nodes once it has doubled (a long session adds and frees many nodes).
void node_map_prune() {
  std::lock_guard<std::mutex> lock(g_node_mutex);
  if (g_item_nodes.size() < g_node_prune_at) {
    return;
  }
  for (auto it = g_item_nodes.begin(); it != g_item_nodes.end();) {
    if (g_iface.object_get_instance_from_id(it->second) == nullptr) {
      g_tag_entered.erase(it->first);
      it = g_item_nodes.erase(it);
    } else {
      ++it;
    }
  }
  for (auto it = g_tag_entered.begin(); it != g_tag_entered.end();) {
    it = g_item_nodes.count(*it) == 0 ? g_tag_entered.erase(it) : std::next(it);
  }
  g_node_prune_at = std::max<std::size_t>(4096, g_item_nodes.size() * 2);
}

std::string string_of(BindId id, void *object) {
  Builtin text(GDEXTENSION_VARIANT_TYPE_STRING);
  ptrcall(id, object, nullptr, text.ptr());
  return utf8_of(text.ptr());
}
}  // namespace rs_adopt_impl

namespace {
// The material a CanvasItem node holds (its own, not an inherited one), in `slot`.
void *node_material(void *node, RefSlot *slot) {
  ptrcall(kItemGetMaterial, node, nullptr, &slot->slot);
  return slot->object();
}

// Preprocess `raw` with a capture-owned temporary Shader: set_path_cache to the
// original's path (so a relative #include resolves as it did for the original; the cache entry
// stays the original's, ~Resource only unregisters itself), set_code(raw), then get_rid(), which
// reaches the hooked shader_create_from_code under the reentrancy flag. That hook records the
// preprocessed code and returns a real empty server shader without compiling the code on the
// server. Destroying the temporary frees that valid empty RID through the hooked free, passed
// straight through. True only when the hook recorded code and returned a valid RID.
bool preprocess_with_temp(const std::string &raw, const std::string &path, std::string *out) {
  ArmPhase phase(&AdoptMaterialStats::arm_shader_temp_setup_ns);
  StringName cls("Shader");
  void *temp = g_iface.classdb_construct_object2(cls.ptr());
  if (temp == nullptr) {
    return false;
  }
  std::uint64_t made = 0;
  hooks_internal_begin(out, &made);
  if (!path.empty() && fault() != AdoptFault::NoIncludePath) {
    OwnedString text(path);
    const GDExtensionConstTypePtr args[1] = {text.data};
    ptrcall(kResourceSetPathCache, temp, args, nullptr);
  }
  phase.set(&AdoptMaterialStats::arm_shader_temp_set_code_ns);
  {
    OwnedString text(raw);
    const GDExtensionConstTypePtr args[1] = {text.data};
    ptrcall(kShaderSetCode, temp, args, nullptr);
  }
  phase.set(&AdoptMaterialStats::arm_shader_temp_get_rid_ns);
  get_rid(kResourceGetRid, temp);
  phase.set(&AdoptMaterialStats::arm_shader_temp_free_ns);
  g_iface.object_destroy(temp);
  hooks_internal_end();
  return made != 0;
}

// Ensures the mirror knows the Shader resource `shader` (RID `rid`), adopting it with its
// preprocessed code (or the typed shader-adopt-include) and its default textures.
bool ensure_shader(void *shader, std::uint64_t rid) {
  ArmPhase phase(&AdoptMaterialStats::arm_shader_cached_ns);
  if (g_arm_profile) ++g_arm_profile->arm_shader_cached;
  if (rid == 0 || shader == nullptr) {
    return false;
  }
  Mirror &m = mirror_instance();
  if (m.knows_shader(rid)) {
    return true;
  }
  if (mat_sabotage() == AdoptMaterialSabotage::None && replay_shader_descriptor(rid)) return true;
  phase.set(&AdoptMaterialStats::arm_shader_get_code_ns);
  if (g_arm_profile) {
    --g_arm_profile->arm_shader_cached;
    ++g_arm_profile->arm_shader_preprocessed;
  }
  ShaderDescriptor descriptor;
  std::uint64_t epoch;
  { std::lock_guard<std::mutex> lock(g_descriptor_mutex); epoch = g_descriptor_epoch; }
  const std::string raw = string_of(kShaderGetCode, shader);
  phase.set(&AdoptMaterialStats::arm_shader_temp_setup_ns);
  std::string code;
  bool refused = false;
  if (mat_sabotage() == AdoptMaterialSabotage::RawShaderCode) {
    code = raw;  // the sabotage: get_code() as the server never received it
  } else if (!g_bind[kResourceSetPathCache]) {
    // No shader_create_from_code hook can observe a temporary shader here.
    refused = has_directive(raw, "#");
    if (!refused) code = raw;
  } else if (!preprocess_with_temp(raw, string_of(kResourceGetPath, shader), &code)) {
    code = raw;  // no code reached the server (an empty source): what the original got too
  } else if (has_include_directive(code)) {
    refused = true;  // Q5: the preprocessor left the #include (it could not resolve it)
  }
  phase.set(&AdoptMaterialStats::arm_shader_adopt_ns);
  const bool adopted = refused
                           ? hooks_adopt_shader_refused(rid, rs2::ShaderReason::ShaderAdoptInclude)
                           : hooks_adopt_shader(rid, code);
  if (adopted) {
    mat_stat([refused](AdoptMaterialStats &s) {
      ++s.shaders;
      if (refused) ++s.shaders_include_refused;
    });
  }
  phase.set(&AdoptMaterialStats::arm_shader_defaults_ns);
  if (adopted && !refused) {
    // Shader defaults (Shader::set_default_texture_parameter): index 0 of every sampler uniform.
    for (const UniformDecl &u : scan_uniforms(code)) {
      if (!u.sampler) continue;
      RefSlot texture;
      StringName name(u.name.c_str());
      const std::int64_t index = 0;
      const GDExtensionConstTypePtr args[2] = {name.ptr(), &index};
      ptrcall(kShaderGetDefaultTextureParameter, shader, args, &texture.slot);
      const std::uint64_t tex =
          texture.object() != nullptr ? get_rid(kResourceGetRid, texture.object()) : 0;
      if (tex != 0) {
        const TextureProof proof = gl_texture_readback() ? texture_resource_proof(texture.object(), tex)
                                                          : TextureProof::Unknown;
        if (gl_texture_readback()) remember_texture_proof(tex, proof);
        descriptor.defaults.push_back({{u.name, 0, tex}, proof});
        hooks_adopt_default_texture(rid, u.name, tex, 0, proof);
        mat_stat([](AdoptMaterialStats &s) { ++s.default_textures; });
      }
    }
  }
  if (adopted && mat_sabotage() == AdoptMaterialSabotage::None) {
    descriptor.code = code;
    descriptor.refused = refused;
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    if (epoch == g_descriptor_epoch) g_shader_descriptors[rid] = std::move(descriptor);
  }
  return m.knows_shader(rid);
}

// D12: the template shader of a CanvasItemMaterial's mode. `named` is the RID a hooked call named
// (0 when none did: an adopted material's shader RID has no getter). Returns the RID the mirror
// knows the shader by, 0 when none.
std::uint64_t ensure_cim_shader(void *cim, std::uint64_t named) {
  ArmPhase phase(&AdoptMaterialStats::arm_shader_cached_ns);
  if (g_arm_profile) ++g_arm_profile->arm_shader_cached;
  Mirror &m = mirror_instance();
  if (named != 0 && m.knows_shader(named)) {
    return named;
  }
  const int blend = static_cast<int>(get_int(kCimGetBlendMode, cim));
  const int light = static_cast<int>(get_int(kCimGetLightMode, cim));
  const bool particles = get_bool(kCimGetParticlesAnimation, cim);
  const int key = blend | (light << 4) | ((particles ? 1 : 0) << 8);
  const auto synthetic = g_cim_synthetic.find(key);
  if (synthetic != g_cim_synthetic.end() && m.knows_shader(synthetic->second)) {
    if (named == 0) {
      return synthetic->second;
    }
    m.shader_rebind(synthetic->second, named);
    g_cim_synthetic.erase(synthetic);
    return m.knows_shader(named) ? named : 0;
  }
  GDExtensionGodotVersion2 version;
  std::memset(&version, 0, sizeof(version));
  g_iface.get_godot_version2(&version);
  const std::string code = canvas_item_material_code(
      canvas_item_material_version_text(version.string != nullptr ? version.string : "",
                                        version.build != nullptr ? version.build : ""),
      blend, light, particles);
  if (code.empty()) {
    return 0;
  }
  const std::uint64_t rid = named != 0 ? named : (kSyntheticShader | static_cast<std::uint64_t>(key));
  if (hooks_adopt_shader(rid, code)) {
    mat_stat([](AdoptMaterialStats &s) {
      ++s.shaders;
      ++s.shaders_builtin;
    });
    if (named == 0) {
      g_cim_synthetic[key] = rid;
    }
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    g_shader_descriptors[rid] = {code, false, {}};
  }
  return m.knows_shader(rid) ? rid : 0;
}

std::unique_ptr<VariantSlot> int_variant(std::int64_t value) {
  auto v = std::make_unique<VariantSlot>();
  g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_INT)(v->data, &value);
  return v;
}

std::unique_ptr<VariantSlot> bool_variant(bool value) {
  auto v = std::make_unique<VariantSlot>();
  GDExtensionBool b = value ? 1 : 0;
  g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_BOOL)(v->data, &b);
  return v;
}

// A parameter value as the server received it: a texture Object becomes its RID
// (ShaderMaterial::set_shader_parameter, material.cpp:465-475); null when there is none to send.
std::unique_ptr<VariantSlot> server_value(std::unique_ptr<VariantSlot> v) {
  if (v->type() == GDEXTENSION_VARIANT_TYPE_NIL) {
    return nullptr;
  }
  if (v->type() != GDEXTENSION_VARIANT_TYPE_OBJECT) {
    return v;
  }
  void *object = nullptr;
  g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT)(&object, v->data);
  void *resource = as(object, g_mat_tags.resource);
  std::uint64_t rid = resource != nullptr ? get_rid(kResourceGetRid, resource) : 0;
  return server_texture_value(resource, rid);
}
}  // namespace

namespace rs_adopt_impl {
std::unique_ptr<VariantSlot> server_texture_value(void *resource, std::uint64_t rid) {
  if (rid == 0) {
    return nullptr;
  }
  auto out = std::make_unique<VariantSlot>();
  out->texture_proof = texture_resource_proof(resource, rid);
  g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_RID)(out->data, &rid);
  return out;
}
// D11/D12: adopts the Material resource `material` (RID `rid`) with its shader and parameters.
bool adopt_material_object(void *material, std::uint64_t rid, bool at_arm) {
  ArmPhase phase(&AdoptMaterialStats::arm_material_params_ns);
  if (g_arm_profile) ++g_arm_profile->arm_material_calls;
  Mirror &m = mirror_instance();
  if (m.knows_material(rid)) {
    return true;
  }
  const bool skip = mat_sabotage() == AdoptMaterialSabotage::SkipParams;
  std::uint64_t shader_rid = 0;
  std::vector<AdoptParam> params;
  std::vector<std::shared_ptr<VariantSlot>> cached_values;
  bool shader_material = false;
  if (as(material, g_mat_tags.shader_material) != nullptr) {
    shader_material = true;
    RefSlot shader;
    ptrcall(kShaderMaterialGetShader, material, nullptr, &shader.slot);
    if (shader.object() != nullptr) {
      shader_rid = get_rid(kResourceGetRid, shader.object());
      ensure_shader(shader.object(), shader_rid);
    }
    std::string code;
    if (shader_rid != 0 && !m.shader_code_of(shader_rid, &code)) {
      // shader-adopt-include: no recovered code, so the parameter names come from the source
      // (an included file's uniforms are missed; the material is unsupported through its shader).
      code = string_of(kShaderGetCode, shader.object());
    }
    if (!skip && shader_rid != 0 && !code.empty()) {
      std::set<std::string> seen;
      std::vector<std::string> names;
      for (const auto &u : scan_uniforms(code))
        if (seen.insert(u.name).second) names.push_back(u.name);
      cached_values = material_values(rid, shader_rid, names, [&](const std::string &key) {
        auto v = std::make_unique<VariantSlot>();
        StringName name(key.c_str());
        const GDExtensionConstTypePtr args[] = {name.ptr()};
        ptrcall(kShaderMaterialGetShaderParameter, material, args, v->data);
        auto sent = server_value(std::move(v));
        return sent ? std::shared_ptr<VariantSlot>(std::move(sent)) : std::make_shared<VariantSlot>();
      });
      for (std::size_t i = 0; i < names.size(); ++i) {
        if (cached_values[i]->type() != GDEXTENSION_VARIANT_TYPE_NIL)
          params.push_back({names[i], cached_values[i]->data, cached_values[i]->texture_proof});
      }
      // The cache owns the slots through hooks_adopt_material below.

    }
  } else if (as(material, g_mat_tags.cim) != nullptr) {
    {
      std::lock_guard<std::mutex> lock(g_descriptor_mutex);
      const auto it = g_material_values.find(rid);
      if (it != g_material_values.end()) shader_rid = it->second.shader;
    }
    bool shader_ready = shader_rid != 0 && m.knows_shader(shader_rid);
    if (shader_rid != 0 && !shader_ready) {
      ArmPhase shader_phase(&AdoptMaterialStats::arm_shader_cached_ns);
      if (g_arm_profile) ++g_arm_profile->arm_shader_cached;
      shader_ready = replay_shader_descriptor(shader_rid);
    }
    if (!shader_ready)
      shader_rid = ensure_cim_shader(material, 0);
    else if ((shader_rid & kSyntheticShader) != 0)
      // The arm cleared this index. A replay must register its synthetic identity so a later
      // engine RID rebinds the existing shader instead of publishing a second shader.
      g_cim_synthetic[static_cast<int>(shader_rid & ~kSyntheticShader)] = shader_rid;
    if (!skip) {
      // The three parameters CanvasItemMaterial's constructor and setters send.
      const std::vector<std::string> names = {
          "particles_anim_h_frames", "particles_anim_v_frames", "particles_anim_loop"};
      cached_values = material_values(rid, shader_rid, names, [&](const std::string &key) {
        if (key == "particles_anim_loop")
          return std::shared_ptr<VariantSlot>(bool_variant(get_bool(kCimGetParticlesAnimLoop, material)));
        return std::shared_ptr<VariantSlot>(int_variant(get_int(
            key == "particles_anim_h_frames" ? kCimGetParticlesAnimHFrames : kCimGetParticlesAnimVFrames,
            material)));
      });
      for (std::size_t i = 0; i < names.size(); ++i)
        params.push_back({names[i], cached_values[i]->data, cached_values[i]->texture_proof});
    }
  } else {
    return false;  // no recipe for this class: the hooks' unknown-material stays
  }
  if (hooks_adopt_material(rid, shader_rid, params)) {
    const std::uint32_t count = static_cast<std::uint32_t>(params.size());
    mat_stat([&](AdoptMaterialStats &s) {
      ++s.materials;
      if (shader_material) ++s.shader_materials;
      else ++s.canvas_item_materials;
      if (at_arm) ++s.at_arm;
      s.params += count;
    });
  }
  return m.knows_material(rid);
}
}  // namespace rs_adopt_impl

namespace {
// a shader the registry holds, adopted from the code
// the server was given (the preprocessed code a born capture carries: no temporary Shader, no
// include to resolve) and its recorded default textures. No getter is read, so the dummy
// renderer's empty shader_get_code does not matter. True when the mirror knows the shader.
bool adopt_shader_registered(std::uint64_t rid, const rs::RegistryShader &reg) {
  Mirror &m = mirror_instance();
  if (m.knows_shader(rid)) {
    return true;
  }
  const std::string code = reg.code != nullptr ? rs::decode_string(reg.code.get()) : std::string();
  if (hooks_adopt_shader(rid, code)) {
    mat_stat([](AdoptMaterialStats &s) {
      ++s.shaders;
      ++s.shaders_registry;
    });
    for (const rs::RegistryDefaultTexture &d : reg.defaults) {
      hooks_adopt_default_texture(rid, d.name, d.texture, d.index);
      mat_stat([](AdoptMaterialStats &s) { ++s.default_textures; });
    }
  }
  return m.knows_shader(rid);
}

// A server's declared parameter names, including generated particle uniforms. This is the
// engine's list rather than a source scanner, so arrays and preprocessed declarations survive.
std::vector<ServerParameter> server_parameters(std::uint64_t shader, void *server) {
  std::uint64_t epoch;
  {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    const auto it = g_shader_parameters.find(shader);
    if (it != g_shader_parameters.end()) return it->second;
    epoch = g_descriptor_epoch;
  }
  Builtin list(GDEXTENSION_VARIANT_TYPE_ARRAY);
  const GDExtensionConstTypePtr args[] = {&shader};
  ptrcall(kRsShaderGetParameterList, server, args, list.ptr());
  std::vector<ServerParameter> result;
  for (std::int64_t i = 0; i < array_size(list.ptr()); ++i) {
    void *entry = g_iface.array_operator_index_const(list.ptr(), i);
    if (entry == nullptr || g_iface.variant_get_type(entry) != GDEXTENSION_VARIANT_TYPE_DICTIONARY)
      continue;
    Builtin dict(GDEXTENSION_VARIANT_TYPE_DICTIONARY);
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_DICTIONARY)(dict.ptr(), entry);
    VariantSlot name, type;
    dict_get(dict.ptr(), "name", &name);
    dict_get(dict.ptr(), "type", &type);
    if (name.type() != GDEXTENSION_VARIANT_TYPE_STRING) continue;
    Builtin text(GDEXTENSION_VARIANT_TYPE_STRING);
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING)(text.ptr(), name.data);
    const std::string key = utf8_of(text.ptr());
    std::int64_t kind = 0;
    variant_as(&type, GDEXTENSION_VARIANT_TYPE_INT, &kind);
    if (key.empty() || kind == GDEXTENSION_VARIANT_TYPE_NIL) continue;  // group headings
    std::int32_t count = kind == GDEXTENSION_VARIANT_TYPE_OBJECT ? 1 : 0;
    result.push_back({key, count});
  }
  {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    if (epoch == g_descriptor_epoch) g_shader_parameters[shader] = result;
  }
  return result;
}
}  // namespace

namespace rs_adopt_impl {
// Retained code covers headless and born captures. A rendered late attach reads the server's
// preprocessed code and default textures once, before the material or emitter is published.
bool materialize_shader(std::uint64_t rid) {
  ArmPhase phase(&AdoptMaterialStats::arm_shader_cached_ns);
  if (g_arm_profile) ++g_arm_profile->arm_shader_cached;
  if (rid == 0) return false;
  Mirror &m = mirror_instance();
  if (m.knows_shader(rid)) return true;
  rs::RegistryShader reg;
  if (rs::registry_on() && rs::registry_shader(rid, &reg) && reg.code != nullptr)
    return adopt_shader_registered(rid, reg);
  if (g_res_dummy_host.load(std::memory_order_relaxed))
    return rs::registry_on() && rs::registry_shader(rid, &reg) && adopt_shader_registered(rid, reg);
  if (std::this_thread::get_id() != g_res_main) return false;
  void *server = singleton_object("RenderingServer");
  if (server == nullptr) return false;
  if (replay_shader_descriptor(rid)) return true;
  phase.set(&AdoptMaterialStats::arm_shader_readback_ns);
  if (g_arm_profile) {
    --g_arm_profile->arm_shader_cached;
    ++g_arm_profile->arm_shader_readback;
  }
  ShaderDescriptor descriptor;
  std::uint64_t epoch;
  { std::lock_guard<std::mutex> lock(g_descriptor_mutex); epoch = g_descriptor_epoch; }
  Builtin code(GDEXTENSION_VARIANT_TYPE_STRING);
  const GDExtensionConstTypePtr args[] = {&rid};
  ptrcall(kRsShaderGetCode, server, args, code.ptr());
  descriptor.code = utf8_of(code.ptr());
  if (hooks_adopt_shader(rid, descriptor.code)) {
    mat_stat([](AdoptMaterialStats &s) { ++s.shaders; });
    // Lean descriptors retain indexed defaults whose array length has no public getter.
    for (const auto &d : reg.defaults) {
      const TextureProof proof = remembered_texture_proof(d.texture);
      descriptor.defaults.push_back({d, proof});
      hooks_adopt_default_texture(rid, d.name, d.texture, d.index, proof);
      mat_stat([](AdoptMaterialStats &s) { ++s.default_textures; });
    }
    for (const auto &param : server_parameters(rid, server)) {
      StringName name(param.name.c_str());
      for (std::int64_t index = 0; index < param.texture_count; ++index) {
        std::uint64_t texture = 0;
        const GDExtensionConstTypePtr defaults[] = {&rid, name.ptr(), &index};
        ptrcall(kRsShaderGetDefaultTexture, server, defaults, &texture);
        if (texture == 0) continue;
        const auto retained = std::find_if(reg.defaults.begin(), reg.defaults.end(), [&](const auto &d) {
          return d.name == param.name && d.index == index;
        });
        if (retained != reg.defaults.end()) continue;
        const TextureProof proof = remembered_texture_proof(texture);
        descriptor.defaults.push_back({{param.name, static_cast<std::int32_t>(index), texture}, proof});
        hooks_adopt_default_texture(rid, param.name, texture, static_cast<std::int32_t>(index), proof);
        mat_stat([](AdoptMaterialStats &s) { ++s.default_textures; });
      }
    }
  }
  if (m.knows_shader(rid)) {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    if (epoch == g_descriptor_epoch) g_shader_descriptors[rid] = std::move(descriptor);
  }
  return m.knows_shader(rid);
}

// LAR3: a material the registry holds, adopted from its recorded shader binding (the shader
// adopted first, from the registry when registered; a pre-load shader stays the mirror's pending
// reference, for the residual) and its recorded parameters (texture values adopted by
// hooks_adopt_material). No getter is read, so the dummy's NIL material_get_param does not matter.
bool adopt_material_registered(std::uint64_t rid, const rs::RegistryMaterial &reg, bool at_arm) {
  ArmPhase phase(&AdoptMaterialStats::arm_material_params_ns);
  if (g_arm_profile) ++g_arm_profile->arm_material_calls;
  Mirror &m = mirror_instance();
  if (m.knows_material(rid)) {
    return true;
  }
  if (reg.shader != 0) {
    materialize_shader(reg.shader);
  }
  std::vector<AdoptParam> params;
  std::vector<std::shared_ptr<VariantSlot>> cached_values;
  if (reg.readback && !g_res_dummy_host.load(std::memory_order_relaxed) &&
      std::this_thread::get_id() != g_res_main) return false;
  if (reg.readback && !g_res_dummy_host.load(std::memory_order_relaxed) && reg.shader != 0 &&
      mat_sabotage() != AdoptMaterialSabotage::SkipParams) {
    void *server = singleton_object("RenderingServer");
    if (server == nullptr) return false;
    std::vector<std::string> names;
    for (const auto &param : server_parameters(reg.shader, server)) names.push_back(param.name);
    cached_values = material_values(rid, reg.shader, names, [&](const std::string &key) {
      auto value = std::make_shared<VariantSlot>();
      StringName name(key.c_str());
      const GDExtensionConstTypePtr args[] = {&rid, name.ptr()};
      ptrcall(kRsMaterialGetParam, server, args, value->data);
      return value;
    });
    for (std::size_t i = 0; i < names.size(); ++i) {
      // NIL means no override. Keep the shader's default, including its default texture.
      if (cached_values[i]->type() != GDEXTENSION_VARIANT_TYPE_NIL)
        params.push_back({names[i], cached_values[i]->data, cached_values[i]->texture_proof});
    }
  } else if (mat_sabotage() != AdoptMaterialSabotage::SkipParams) {
    params.reserve(reg.params.size());
    for (const rs::RegistryParam &p : reg.params) {
      params.push_back({p.name.str(), p.value.get()});
    }
  }
  if (hooks_adopt_material(rid, reg.shader, params)) {
    const std::uint32_t count = static_cast<std::uint32_t>(params.size());
    mat_stat([&](AdoptMaterialStats &s) {
      ++s.materials;
      ++s.materials_registry;
      if (at_arm) ++s.at_arm;
      s.params += count;
    });
  }
  return m.knows_material(rid);
}
}  // namespace rs_adopt_impl

namespace {
// One drain of the mirror's pending queue (rs_mirror.h take_pending_material_refs; LAR3 replaced
// G8m's epoch-gated scan). A RID the registry holds is adopted from it; anything else goes to the
// residual reader (M12-M14: the drawing item's node, its Material's and Shader's getters).
void resolve_pending_once(bool at_arm) {
  Mirror &m = mirror_instance();
  const Mirror::PendingMaterialRefs pending = m.take_pending_material_refs();
  const std::uint32_t taken =
      static_cast<std::uint32_t>(pending.items.size() + pending.materials.size());
  mat_stat([taken](AdoptMaterialStats &s) { s.pending_refs += taken; });
  for (const auto &ref : pending.items) {
    if (g_mat_refused_items.count(ref) != 0) continue;
    rs::RegistryMaterial reg;
    if (rs::registry_on() && rs::registry_material(ref.second, &reg)) {
      if (adopt_material_registered(ref.second, reg, at_arm)) {
        hooks_adopt_item_material(ref.first, ref.second);
      } else {
        g_mat_refused_items.insert(ref);
        mat_stat([](AdoptMaterialStats &s) { ++s.materials_refused; });
      }
      continue;
    }
    void *node = node_of(ref.first);
    RefSlot slot;
    void *material = node != nullptr ? node_material(node, &slot) : nullptr;
    if (material != nullptr && get_rid(kResourceGetRid, material) == ref.second &&
        adopt_material_object(material, ref.second, at_arm)) {
      hooks_adopt_item_material(ref.first, ref.second);
    } else {
      g_mat_refused_items.insert(ref);
      mat_stat([](AdoptMaterialStats &s) { ++s.materials_refused; });
    }
  }
  for (const auto &ref : pending.materials) {
    const auto key = std::make_pair(ref.material, ref.shader);
    if (g_mat_refused_shaders.count(key) != 0) continue;
    if (materialize_shader(ref.shader)) {  // LAR3: a registered shader needs no item
      hooks_adopt_material_shader(ref.material, ref.shader);
      mat_stat([](AdoptMaterialStats &s) { ++s.shaders_lazy; });
      continue;
    }
    if (ref.items.empty()) continue;  // no holder yet: its first item queues it again
    bool done = false;
    for (std::uint64_t item : ref.items) {
      void *node = node_of(item);
      RefSlot slot;
      void *material = node != nullptr ? node_material(node, &slot) : nullptr;
      if (material == nullptr || get_rid(kResourceGetRid, material) != ref.material) continue;
      std::uint64_t got = 0;
      if (as(material, g_mat_tags.shader_material) != nullptr) {
        RefSlot shader;
        ptrcall(kShaderMaterialGetShader, material, nullptr, &shader.slot);
        if (shader.object() != nullptr &&
            get_rid(kResourceGetRid, shader.object()) == ref.shader &&
            ensure_shader(shader.object(), ref.shader)) {
          got = ref.shader;
        }
      } else if (as(material, g_mat_tags.cim) != nullptr) {
        got = ensure_cim_shader(material, ref.shader);
      }
      if (got == ref.shader) {
        hooks_adopt_material_shader(ref.material, ref.shader);
        mat_stat([](AdoptMaterialStats &s) { ++s.shaders_lazy; });
        done = true;
      }
      break;
    }
    if (!done) {
      g_mat_refused_shaders.insert(key);
      mat_stat([](AdoptMaterialStats &s) { ++s.shaders_refused; });
    }
  }
}

// Drains until nothing is queued: adopting a registered material whose shader predates the load
// (the process-global CanvasItemMaterial cache) queues that shader reference, resolved in the same
// frame. Bounded: a reference is refused or resolved once, and the refused sets keep it so.
void resolve_pending(bool at_arm) {
  Mirror &m = mirror_instance();
  for (int round = 0; round < 4 && m.has_pending_material_refs(); ++round) {
    const auto start = g_arm_profile ? g_arm_clock() : 0;
    if (g_arm_profile) ++g_arm_profile->arm_resolve_rounds;
    resolve_pending_once(at_arm);
    if (g_arm_profile) g_arm_profile->arm_resolve_round_ns[round] += g_arm_clock() - start;
  }
}

bool same_value(const void *a, const void *b) {
  const DecodedParam x = decode_variant(a);
  const DecodedParam y = decode_variant(b);
  return x.status == "ok" && y.status == "ok" && x.type == y.type && x.packed == y.packed &&
         x.n == y.n && x.f == y.f && x.tex_rid == y.tex_rid;
}

// The instance parameters the server holds for an adopted item and a script set
// (canvas_item_get_instance_shader_parameter over the item's list, renderer_canvas_cull.cpp:1943,
// :1957; an unset one reads back NIL, instance_uniforms.cpp:103-108).
void adopt_instance_params(std::uint64_t item) {
  if (!g_bind[kRsCanvasItemGetInstanceShaderParameterList]) return;
  void *rs_singleton = singleton_object("RenderingServer");
  if (rs_singleton == nullptr) {
    return;
  }
  Builtin list(GDEXTENSION_VARIANT_TYPE_ARRAY);
  {
    const GDExtensionConstTypePtr args[1] = {&item};
    ptrcall(kRsCanvasItemGetInstanceShaderParameterList, rs_singleton, args, list.ptr());
  }
  const std::int64_t n = array_size(list.ptr());
  for (std::int64_t i = 0; i < n; ++i) {
    void *element = g_iface.array_operator_index_const(list.ptr(), i);
    if (element == nullptr || g_iface.variant_get_type(element) != GDEXTENSION_VARIANT_TYPE_DICTIONARY) {
      continue;
    }
    Builtin dict(GDEXTENSION_VARIANT_TYPE_DICTIONARY);
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_DICTIONARY)(dict.ptr(), element);
    VariantSlot name_v;
    dict_get(dict.ptr(), "name", &name_v);
    std::string name;
    if (name_v.type() == GDEXTENSION_VARIANT_TYPE_STRING) {
      Builtin text(GDEXTENSION_VARIANT_TYPE_STRING);
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING)(text.ptr(), name_v.data);
      name = utf8_of(text.ptr());
    }  // PropertyInfo::operator Dictionary writes the name as a String (object.cpp)
    if (name.empty()) continue;
    VariantSlot value;
    VariantSlot fallback;
    StringName param(name.c_str());
    const GDExtensionConstTypePtr args[2] = {&item, param.ptr()};
    ptrcall(kRsCanvasItemGetInstanceShaderParameter, rs_singleton, args, value.data);
    ptrcall(kRsCanvasItemGetInstanceShaderParameterDefault, rs_singleton, args, fallback.data);
    // An unset parameter reads back its default (instance_uniforms.cpp:161-163), which no call
    // carried: skip a value that equals the default, type included.
    if (value.type() == GDEXTENSION_VARIANT_TYPE_NIL || same_value(value.data, fallback.data)) {
      continue;
    }
    hooks_adopt_instance_param(item, name, value.data);
    mat_stat([](AdoptMaterialStats &s) { ++s.instance_params; });
  }
}
}  // namespace

void node_map_disconnect_now() {
  if (!g_node_added_connected) {
    return;
  }
  g_node_added_connected = false;
  void *tree = !g_root_finalized && g_iface.object_get_instance_from_id != nullptr
                   ? g_iface.object_get_instance_from_id(g_node_added_tree)
                   : nullptr;
  if (tree != nullptr) {
    StringName signal("node_added");
    ObjectCallable plain(g_callback_target, "_rs_node_added");
    const void *callback = g_iface.object_callbacks ? plain.ptr() : g_node_added_callable;
    if (!callback) return;
    const GDExtensionConstTypePtr args[2] = {signal.ptr(), callback};
    ptrcall(kObjectDisconnect, tree, args, nullptr);
  }
}

void adopt_materials_forget(std::uint64_t rid) {
  std::vector<MaterialValues> dropped;
  std::lock_guard<std::mutex> lock(g_descriptor_mutex);
  ++g_descriptor_epoch;
  g_shader_descriptors.erase(rid);
  g_shader_parameters.erase(rid);
  for (auto it = g_material_values.begin(); it != g_material_values.end();) {
    if (it->first == rid || it->second.shader == rid) {
      dropped.push_back(std::move(it->second));
      it = g_material_values.erase(it);
    } else ++it;
  }
}

void adopt_materials_param_changed(std::uint64_t rid, const void *name) {
  const auto key = decode_string_name(name);
  std::lock_guard<std::mutex> lock(g_descriptor_mutex);
  ++g_descriptor_epoch;
  const auto it = g_material_values.find(rid);
  if (it != g_material_values.end()) it->second.dirty.insert(key);
}

void adopt_materials_attachment_end() {
  std::unordered_map<std::uint64_t, MaterialValues> dropped;
  std::lock_guard<std::mutex> lock(g_descriptor_mutex);
  ++g_descriptor_epoch;
  g_shader_descriptors.clear();
  g_shader_parameters.clear();
  dropped.swap(g_material_values);
}

void adopt_materials_configure(AdoptMaterialSabotage sabotage) {
  {
    std::lock_guard<std::mutex> lock(g_mat_mutex);
    g_mat_stats = AdoptMaterialStats();
  }
  g_mat_sabotage.store(static_cast<int>(sabotage), std::memory_order_release);
  g_mat_refused_items.clear();
  g_mat_refused_shaders.clear();
  g_cim_synthetic.clear();
  g_node_prune_at = 4096;
  // LAR3: the mirror queues unresolved material and shader references from the walk on (the
  // mirror was enabled, and reset, just before; entry.cpp calls this before adopt_at_arm).
  mirror_instance().set_material_refs_queue(g_res_active.load(std::memory_order_acquire) &&
                                            fault() != AdoptFault::NoResources);
  // LAR4: and the emitters whose process material needs work (adopt_particles_resolve's queue).
  mirror_instance().set_ppm_queue(true);
}

AdoptMaterialStats adopt_material_stats() {
  std::lock_guard<std::mutex> lock(g_mat_mutex);
  return g_mat_stats;
}

void adopt_materials_test_clock(std::uint64_t (*clock)()) {
  g_arm_clock = clock ? clock : now_ns;
}

namespace {
// canvas2d: the textures that a global's resource proved 2D. The statement that finds them comes
// before the first stream, which resets the per-stream proofs; a free drops an entry.
std::mutex g_global_proof_mutex;
std::unordered_set<std::uint64_t> g_global_proofs;
// The set's size, so that a free takes no lock while no global has proved a texture.
std::atomic<std::size_t> g_global_proof_count{0};

bool materialize_global(std::uint64_t rid) {
  TextureProof proof = TextureProof::Unknown;
  {
    std::lock_guard<std::mutex> lock(g_global_proof_mutex);
    if (g_global_proofs.count(rid) != 0) proof = TextureProof::Proven;
  }
  return materialize_param_texture(rid, false, proof);
}
}  // namespace

void adopt_materials_at_arm() {
  if (!g_res_active.load(std::memory_order_acquire) || fault() == AdoptFault::NoResources ||
      !mirror_enabled() ||
      !adopt_binds_ready(nullptr) || std::this_thread::get_id() != g_res_main) {
    return;
  }
  AdoptMaterialStats profile;
  const std::uint64_t t0 = g_arm_clock();
  g_arm_profile = &profile;
  g_arm_phase = &AdoptMaterialStats::arm_tag_node_map_ns;
  g_arm_since = t0;
  ++profile.arm_tag_node_map_calls;
  g_mat_tags.resolve();
  node_map_connect();
  arm_phase(&AdoptMaterialStats::arm_resolve_pending_ns);
  resolve_pending(true);
  // canvas2d: a texture that only a global names is adopted like one a material names (none
  // without the grant, whose hooks alone record globals).
  for (std::uint64_t rid : mirror_instance().global_sampler_textures()) {
    materialize_global(rid);
  }
  arm_phase(&AdoptMaterialStats::arm_instance_params_ns);
  if (mat_sabotage() != AdoptMaterialSabotage::SkipParams) {
    for (std::uint64_t item : g_walk_material_items) {
      ++profile.arm_instance_items;
      adopt_instance_params(item);
    }
  }
  arm_phase(nullptr);
  profile.arm_ns = g_arm_since - t0;
  profile.arm_shader_preprocessed_ns = profile.arm_shader_get_code_ns +
      profile.arm_shader_temp_setup_ns + profile.arm_shader_temp_set_code_ns +
      profile.arm_shader_temp_get_rid_ns + profile.arm_shader_temp_free_ns +
      profile.arm_shader_adopt_ns + profile.arm_shader_defaults_ns;
  g_arm_profile = nullptr;
  mat_stat([&](AdoptMaterialStats &s) {
    s.arm_ns += profile.arm_ns;
    s.arm_tag_node_map_calls += profile.arm_tag_node_map_calls;
    for (int i = 0; i < 4; ++i) s.arm_resolve_round_ns[i] += profile.arm_resolve_round_ns[i];
    s.arm_tag_node_map_ns += profile.arm_tag_node_map_ns;
    s.arm_resolve_pending_ns += profile.arm_resolve_pending_ns;
    s.arm_shader_cached_ns += profile.arm_shader_cached_ns;
    s.arm_shader_readback_ns += profile.arm_shader_readback_ns;
    s.arm_shader_preprocessed_ns += profile.arm_shader_preprocessed_ns;
    s.arm_shader_get_code_ns += profile.arm_shader_get_code_ns;
    s.arm_shader_temp_setup_ns += profile.arm_shader_temp_setup_ns;
    s.arm_shader_temp_set_code_ns += profile.arm_shader_temp_set_code_ns;
    s.arm_shader_temp_get_rid_ns += profile.arm_shader_temp_get_rid_ns;
    s.arm_shader_temp_free_ns += profile.arm_shader_temp_free_ns;
    s.arm_shader_adopt_ns += profile.arm_shader_adopt_ns;
    s.arm_shader_defaults_ns += profile.arm_shader_defaults_ns;
    s.arm_material_params_ns += profile.arm_material_params_ns;
    s.arm_instance_params_ns += profile.arm_instance_params_ns;
    s.arm_texture_warm_ns += profile.arm_texture_warm_ns;
    s.arm_texture_queued_ns += profile.arm_texture_queued_ns;
    s.arm_texture_other_ns += profile.arm_texture_other_ns;
    s.arm_resolve_rounds += profile.arm_resolve_rounds;
    s.arm_shader_cached += profile.arm_shader_cached;
    s.arm_shader_readback += profile.arm_shader_readback;
    s.arm_shader_preprocessed += profile.arm_shader_preprocessed;
    s.arm_material_calls += profile.arm_material_calls;
    s.arm_instance_items += profile.arm_instance_items;
    s.arm_texture_warm += profile.arm_texture_warm;
    s.arm_texture_queued += profile.arm_texture_queued;
    s.arm_texture_other += profile.arm_texture_other;
    s.arm_texture_references += profile.arm_texture_references;
    s.arm_texture_in_flight += profile.arm_texture_in_flight;
    s.arm_default_textures += profile.arm_default_textures;
    s.arm_texture_in_flight_ns += profile.arm_texture_in_flight_ns;
    s.arm_default_textures_ns += profile.arm_default_textures_ns;
  });
}

bool materialize_param_texture(std::uint64_t rid, bool shader_default, TextureProof proof) {
  if (!g_arm_profile) return materialize(rid, RefKind::Texture, proof);
  // The outer phase includes known textures and proxy/CanvasTexture dispatch. Each 2D
  // dependency adopts in its own nested phase, so several channels cannot overwrite a result.
  ArmPhase phase(&AdoptMaterialStats::arm_texture_other_ns);
  ++g_arm_profile->arm_texture_references;
  const auto start = g_arm_since;
  const bool result = materialize(rid, RefKind::Texture, proof);
  if (shader_default) {
    ++g_arm_profile->arm_default_textures;
    g_arm_profile->arm_default_textures_ns += g_arm_clock() - start;
  }
  return result;
}

void prove_global_texture(void *resource, std::uint64_t rid) {
  if (texture_resource_proof(resource, rid) != TextureProof::Proven) return;
  std::lock_guard<std::mutex> lock(g_global_proof_mutex);
  g_global_proofs.insert(rid);
  g_global_proof_count.store(g_global_proofs.size(), std::memory_order_release);
}

void drop_global_texture_proof(std::uint64_t rid) {
  if (g_global_proof_count.load(std::memory_order_acquire) == 0) return;
  std::lock_guard<std::mutex> lock(g_global_proof_mutex);
  g_global_proofs.erase(rid);
  g_global_proof_count.store(g_global_proofs.size(), std::memory_order_release);
}

std::size_t global_texture_proof_count() {
  return g_global_proof_count.load(std::memory_order_acquire);
}

void materialize_global_texture(const std::string &name) {
  const std::optional<GlobalWire> shown = mirror_instance().global_shader_value(name);
  if (shown && shown->tex_rid != 0) {
    materialize_global(shown->tex_rid);
  }
}

void adopt_materials_resolve() {
  if (!g_res_active.load(std::memory_order_acquire) || fault() == AdoptFault::NoResources ||
      !mirror_enabled() || !g_binds_resolved ||
      std::this_thread::get_id() != g_res_main) {
    return;
  }
  if (!mirror_instance().has_pending_material_refs()) {
    return;  // LAR3: nothing queued since the last drain
  }
  const std::uint64_t t0 = now_ns();
  node_map_prune();
  resolve_pending(false);
  const std::uint64_t t1 = now_ns();
  mat_stat([&](AdoptMaterialStats &s) {
    ++s.resolve_passes;
    s.resolve_ns += t1 - t0;
  });
}

}  // namespace rs
}  // namespace grc
