// Drives the armed hook thunks through a fake server's shadow table, with adoption active, and
// snapshots every frame.
//   (no argument)  randomized edits; every snapshot is compared with the mirror's full walk. A second
//                  set adds parent cycles, multimeshes, emitters, viewports, shaders and generated
//                  texture variants
//   digest [seeds] the first edits, printing one SHA-256 over every encoded transaction and payload
//   threads        hooks on worker threads while the main thread snapshots (for a race detector)
//   bench          times each hook and the snapshot of a scene shaped like a busy 2D game
// The digest of two builds of the capture must agree.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "abi.h"
#include "calib.h"
#include "entry_internal.h"
#include "fake_godot_iface.h"
#include "hooks.h"
#include "rs_skeleton_shim.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_adopt.h"
#include "rs_captured.h"
#include "rs_mesh_payload.h"
#include "rs_mirror.h"
#include "rs_resource_log.h"
#include "rs_sha256.h"
#include "rs_shader_payload.h"
#include "rs_texture_delivery.h"
#include "rs_texture_payload.h"
#include "rs_texture_worker.h"
#include "vtable.h"

// Counts allocations of a surface buffer's size or more while g_large_bytes is set.
static std::atomic<std::size_t> g_large_bytes{0};
static std::atomic<int> g_large_allocations{0};

[[gnu::noinline]] void *operator new(std::size_t size) {
  const std::size_t large = g_large_bytes.load(std::memory_order_relaxed);
  if (large != 0 && size >= large) g_large_allocations.fetch_add(1, std::memory_order_relaxed);
  if (void *p = std::malloc(size != 0 ? size : 1)) return p;
  throw std::bad_alloc();
}
[[gnu::noinline]] void *operator new[](std::size_t size) { return ::operator new(size); }
[[gnu::noinline]] void operator delete(void *p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void *p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void *p, std::size_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void *p, std::size_t) noexcept { std::free(p); }

#if !SCENEWIRE_DEV_PATHS
// The library keeps no hook log lines without developer paths, so this program has none to take.
std::string grc::rs::ResourceLog::take_lines() { return {}; }
#endif

namespace {
using namespace grc;
using Clock = std::chrono::steady_clock;

enum Slot : std::size_t {
  kItemCreate, kItemClear, kItemParent, kItemTransform, kItemModulate, kItemDrawIndex, kItemVisible,
  kItemMaterial, kItemUseParentMaterial, kAddTransform, kAddGlyph, kAddTexture, kAddMeshSlot,
  kAddRectSlot, kMeshCreateSlot, kMeshSurface, kMeshVertex, kMeshAttribute, kFreeSlot,
  kMaterialCreateSlot, kPlaceholderSlot, kReplaceSlot, kSlots
};
const char *const kNames[kSlots] = {
    "canvas_item_create", "canvas_item_clear", "canvas_item_set_parent", "canvas_item_set_transform",
    "canvas_item_set_modulate", "canvas_item_set_draw_index", "canvas_item_set_visible",
    "canvas_item_set_material", "canvas_item_set_use_parent_material",
    "canvas_item_add_set_transform", "canvas_item_add_msdf_texture_rect_region",
    "canvas_item_add_texture_rect", "canvas_item_add_mesh", "canvas_item_add_rect", "mesh_create",
    "mesh_add_surface", "mesh_surface_update_vertex_region", "mesh_surface_update_attribute_region",
    "free", "material_create", "texture_2d_placeholder_create", "texture_replace"};

std::atomic<std::uint64_t> g_next_rid{1000};
// A method of the fake server: creators hand out the next RID, everything else does nothing.
template <typename R, typename... Args>
R engine(void *, Args...) {
  if constexpr (!std::is_void_v<R>) return R{g_next_rid.fetch_add(1)};
}

// Each slot's own signature (rendering_server.h). The hooks forward through this very type, so the
// stub behind the slot must have it.
template <Slot> struct Method;
template <typename F> struct Signature { using Type = F; };
template <> struct Method<kItemCreate> : Signature<RID(void *)> {};
template <> struct Method<kItemClear> : Signature<void(void *, RID)> {};
template <> struct Method<kItemParent> : Signature<void(void *, RID, RID)> {};
template <> struct Method<kItemTransform> : Signature<void(void *, RID, const Transform2D *)> {};
template <> struct Method<kItemModulate> : Signature<void(void *, RID, const Color *)> {};
template <> struct Method<kItemDrawIndex> : Signature<void(void *, RID, int)> {};
template <> struct Method<kItemVisible> : Signature<void(void *, RID, bool)> {};
template <> struct Method<kItemMaterial> : Signature<void(void *, RID, RID)> {};
template <> struct Method<kItemUseParentMaterial> : Signature<void(void *, RID, bool)> {};
template <> struct Method<kAddTransform> : Signature<void(void *, RID, const Transform2D *)> {};
template <> struct Method<kAddGlyph>
    : Signature<void(void *, RID, const Rect2 *, RID, const Rect2 *, const Color *, int, float, float)> {};
template <> struct Method<kAddTexture>
    : Signature<void(void *, RID, const Rect2 *, RID, bool, const Color *, bool)> {};
template <> struct Method<kAddMeshSlot>
    : Signature<void(void *, RID, const RID *, const Transform2D *, const Color *, RID)> {};
template <> struct Method<kAddRectSlot>
    : Signature<void(void *, RID, const Rect2 *, const Color *, bool)> {};
template <> struct Method<kMeshCreateSlot> : Signature<RID(void *)> {};
template <> struct Method<kMeshSurface> : Signature<void(void *, RID, const SurfaceDataPrefix *)> {};
template <> struct Method<kMeshVertex>
    : Signature<void(void *, RID, int, int, const Vector<std::uint8_t> *)> {};
template <> struct Method<kMeshAttribute>
    : Signature<void(void *, RID, int, int, const Vector<std::uint8_t> *)> {};
template <> struct Method<kFreeSlot> : Signature<void(void *, RID)> {};
template <> struct Method<kMaterialCreateSlot> : Signature<RID(void *)> {};
template <> struct Method<kPlaceholderSlot> : Signature<RID(void *)> {};
template <> struct Method<kReplaceSlot> : Signature<void(void *, RID, RID)> {};

// The engine's CowData layout: reference count, size, elements.
struct Bytes {
  explicit Bytes(std::size_t n) : store(2 + (n + 7) / 8) {
    store[0] = 1;
    store[1] = n;
  }
  std::uint8_t *data() { return reinterpret_cast<std::uint8_t *>(store.data() + 2); }
  std::size_t size() const { return store[1]; }
  Vector<std::uint8_t> vector() { return {0, data()}; }
  std::vector<std::uint64_t> store;
};

struct Server {
  void **vptr = nullptr;
  void *table[2 + kSlots] = {};
  ShadowVtable shadow;

  bool arm() {
    fill(std::make_index_sequence<kSlots>());
    vptr = table + 2;
    Calibration calib;
    for (std::size_t i = 0; i < kSlots; ++i) calib.slots.emplace_back(kNames[i], i);
    HookPlan plan;
    hooks_plan(calib, &plan);
    std::string error;
    return shadow.arm(this, kSlots, plan.replacements, &error);
  }
  template <std::size_t... I>
  void fill(std::index_sequence<I...>) {
    ((table[2 + I] = reinterpret_cast<void *>(
          static_cast<typename Method<static_cast<Slot>(I)>::Type *>(&engine))),
     ...);
  }
  template <Slot S, typename... Args>
  auto call(Args... args) {
    return reinterpret_cast<typename Method<S>::Type *>(vptr[S])(this, args...);
  }
  template <Slot S>
  RID create() { return call<S>(); }
};

const Transform2D kIdentity{{{1, 0}, {0, 1}, {0, 0}}};
Transform2D moved(float x) { return {{{1, 0}, {0, 1}, {x, 2 * x}}}; }
const Color kWhite{1, 1, 1, 1};
const Rect2 kUnit{{0, 0}, {8, 8}};

rs::PayloadPtr g_image;
rs::PayloadCopy image_copy() {
  static const rs::PayloadCopy copy = [] {
    const std::vector<std::uint8_t> pixels(64, 7);
    rs::PayloadCopy c;
    c.status = "ok";
    c.format = 5;
    c.width = c.height = 4;
    c.mipmaps_known = true;
    c.data_bytes = 64;
    auto payload = std::make_shared<rs::PayloadBytes>(
        rs::encode_payload(5, 4, 4, false, pixels.data(), pixels.size()));
    c.payload_bytes = static_cast<std::int64_t>(payload->size());
    c.hash = sha256_hex(payload->data(), payload->size());
    g_image = payload;
    return c;
  }();
  return copy;
}

void start_stream(bool wide = false) {
  rs::mirror_enable(false);
  rs::mirror_release();
  rs::resource_log().release();
  hooks_release_arm();  // the hooks' own mesh buffers: RIDs restart with every run
  auto &m = rs::mirror_instance();
  m.set_multimesh({.enabled = wide});
  m.set_particles({.enabled = wide});
  m.set_viewports(wide);
  m.set_v11({});
  rs::mirror_enable(true);
  m.set_root(1, 2, rs2::kIdentityXform);
  m.set_unknown_item_policy(rs2::UnknownItemPolicy::Skip);
  m.set_dynamic_hash_readers(false, true);
  rs::resource_log().start(0, 1, false);
  rs::adopt_resources_begin(rs::AdoptFault::None, true);
}

RID make_mesh(Server &s, std::size_t vertices, std::uint8_t seed) {
  Bytes vertex(vertices * 8), attribute(vertices * 12);
  std::memset(vertex.data(), seed, vertex.size());
  std::memset(attribute.data(), seed, attribute.size());
  SurfaceDataPrefix sd{};
  sd.primitive = 3;
  sd.format = 1u | (1u << 3) | (1u << 4) | (1ull << 25);  // vertex, colour, uv, 2D vertices
  sd.vertex_data = vertex.vector();
  sd.attribute_data = attribute.vector();
  sd.vertex_count = static_cast<std::uint32_t>(vertices);
  const RID mesh = s.create<kMeshCreateSlot>();
  s.call<kMeshSurface>(mesh, static_cast<const SurfaceDataPrefix *>(&sd));
  return mesh;
}

void glyph(Server &s, RID item, RID texture, float x) {
  const Rect2 rect{{x, 0}, {8, 8}};
  s.call<kAddGlyph>(item, &rect, texture, &kUnit, &kWhite, 0, 4.0f, 1.0f);
}

// ---- randomized edits ------------------------------------------------------------------------

// The edits only some streams make, sent to the mirror directly. Every table an item's published
// entry can read moves here: materials and their shaders, meshes behind multimeshes and emitters,
// textures behind canvas textures and proxies, and the parent chain, cycles included.
class WideEdits {
 public:
  using Mirror = rs::Mirror;
  WideEdits(Server &s, std::mt19937 &random, std::vector<RID> &items, std::vector<RID> &meshes,
            std::vector<RID> &materials, std::vector<RID> &textures, const rs::PayloadCopy &refused)
      : s_(s), random_(random), items_(items), meshes_(meshes), materials_(materials),
        textures_(textures), refused_(refused) {
    rs::BasisConfig config;
    config.min_px = 1;
    rs::texture_delivery_set_basis(true, config);
    rs::DeliveryPolicy policy;
    policy.mode = "basis-uastc";
    rs::texture_delivery_set_policy(policy);
    m_.set_basis_submit([this](const rs::BasisJobPtr &job) {
      jobs_.push_back(job);
      return true;
    });
    for (auto &rid : shaders_) new_shader(&rid, 0);
    for (auto &rid : multimeshes_) new_multimesh(&rid, 0);
    for (auto &rid : emitters_) new_emitter(&rid, 0);
    for (auto &rid : viewports_) new_viewport(&rid, 0);
  }
  ~WideEdits() {
    m_.set_basis_submit({});
    rs::texture_delivery_set_basis(false, rs::BasisConfig());
    rs::texture_delivery_set_policy(rs::DeliveryPolicy());
  }

  void edit(std::uint64_t f) {
    if (items_.size() < 2) return;
    switch (pick(22)) {
      case 0: case 1: {
        // A parent cycle of two or three, all drawing with their parent's material.
        const RID ring[3] = {item(), item(), item()};
        const std::uint32_t n = 2 + pick(2);
        for (std::uint32_t i = 0; i < n; ++i) {
          s_.call<kItemParent>(ring[i], ring[(i + 1) % n]);
          s_.call<kItemUseParentMaterial>(ring[i], true);
        }
        s_.call<kItemMaterial>(ring[0], material());
        break;
      }
      case 2: s_.call<kItemUseParentMaterial>(item(), pick(4) != 0); break;
      case 3: m_.material_set_shader(material().id, pick(5) == 0 ? 66 : any(shaders_), f); break;
      case 4: {
        rs::DecodedParam value;
        value.type = pick(4) == 0 ? "string" : "rid";
        value.status = value.type == "rid" ? "ok" : "unsupported";
        value.n = 1;
        value.tex_rid = texture();
        m_.material_set_param(material().id, "map", value, f);
        break;
      }
      case 5: m_.shader_set_code(any(shaders_), code(), f); break;
      case 6: m_.shader_set_default_texture_parameter(any(shaders_), "map", texture(), 0, f); break;
      case 7: {
        const std::size_t at = pick(3);
        s_.call<kFreeSlot>(RID{shaders_[at]});
        new_shader(&shaders_[at], f);
        break;
      }
      case 8: {
        const std::size_t at = pick(3);
        s_.call<kFreeSlot>(RID{multimeshes_[at]});
        new_multimesh(&multimeshes_[at], f);
        break;
      }
      case 9: m_.multimesh_set_mesh(any(multimeshes_), mesh(), f); break;
      case 10: m_.add_multimesh(item().id, pick(8) == 0 ? 66 : any(multimeshes_), texture(), f); break;
      case 11: {
        const std::size_t at = pick(3);
        s_.call<kFreeSlot>(RID{emitters_[at]});
        new_emitter(&emitters_[at], f);
        break;
      }
      case 12: set_pass(any(emitters_), f); break;
      case 13: m_.add_particles(item().id, pick(8) == 0 ? 66 : any(emitters_), texture(), f); break;
      case 14: {
        const std::uint64_t rid = next_++;
        m_.canvas_texture_create(rid, f);
        m_.canvas_texture_set_channel(rid, pick(5) == 0 ? 1 : 0, texture(), f);
        put(rid);
        break;
      }
      case 15: {
        const std::uint64_t rid = next_++;
        m_.texture_proxy_create(rid, texture(), pick(2) == 0 ? any(viewports_) : 0, f);
        put(rid);
        proxies_.push_back(rid);
        break;
      }
      case 16:
        if (!proxies_.empty())
          m_.texture_proxy_update(any(proxies_), texture(), pick(3) == 0 ? any(viewports_) : 0, f);
        break;
      case 17: {
        const std::size_t at = pick(2);
        s_.call<kFreeSlot>(RID{viewports_[at]});
        new_viewport(&viewports_[at], f);
        break;
      }
      case 18: {
        const auto vp = any(viewports_);
        m_.viewport_set_active(vp, pick(2) == 0, f);
        m_.viewport_set_size(vp, 8 + static_cast<int>(pick(3)), 8, f);
        s_.call<kItemParent>(item(), RID{vp + 1});  // the canvas made with it
        break;
      }
      case 19: {
        const bool bad = pick(3) == 0;
        m_.texture_2d_update(texture(), bad ? refused_ : image_copy(), bad ? nullptr : g_image, 0, f);
        break;
      }
      case 20: {
        // The source of a replacement is gone afterwards; its place takes the target.
        const std::size_t to = pick(textures_.size()), from = pick(textures_.size());
        if (textures_[to].id != textures_[from].id) {
          m_.texture_replace(textures_[to].id, textures_[from].id, f);
          textures_[from] = textures_[to];
        }
        break;
      }
      case 21: m_.attach_skeleton(item().id, pick(2), f); break;
    }
  }

  // A generated variant arrives (or fails) some frames after its image.
  void before_snapshot() {
    while (!jobs_.empty() && pick(3) == 0) {
      const std::size_t at = pick(jobs_.size());
      rs::BasisJob::Outcome made;
      made.ok = pick(4) != 0;
      if (made.ok) {
        const std::vector<std::uint8_t> bytes(32, static_cast<std::uint8_t>(pick(5)));
        const auto body = std::make_shared<rs::PayloadBytes>(bytes);
        made.hash = sha256_hex(body->data(), body->size());
        made.params = "test";
        made.body = body;
        ++variants;
      }
      if (jobs_[at]->try_start()) jobs_[at]->finish(std::move(made));
      jobs_.erase(jobs_.begin() + static_cast<std::ptrdiff_t>(at));
    }
    m_.service_basis(true, false);
  }

  std::uint64_t variants = 0;

 private:
  std::uint32_t pick(std::size_t n) { return static_cast<std::uint32_t>(random_() % n); }
  template <typename T> std::uint64_t any(const T &from) { return from[pick(from.size())]; }
  RID item() { return items_[pick(items_.size())]; }
  RID material() { return materials_[pick(materials_.size())]; }
  std::uint64_t mesh() { return pick(6) == 0 ? 66 : meshes_[pick(meshes_.size())].id; }
  std::uint64_t texture() { return textures_[pick(textures_.size())].id; }
  void put(std::uint64_t rid) {
    // Frees what it replaces, unless a replacement left the same texture in two places.
    RID &slot = textures_[pick(textures_.size())];
    if (std::count_if(textures_.begin(), textures_.end(), [&](RID t) { return t.id == slot.id; }) == 1)
      s_.call<kFreeSlot>(slot);
    slot = RID{rid};
  }
  rs::ShaderCodeInput code() {
    rs::ShaderCodeInput input;
    const std::string text = "shader_type canvas_item; // " + std::to_string(pick(4));
    const auto payload = std::make_shared<rs::PayloadBytes>(rs::encode_payload(text));
    input.copy.status = pick(3) == 0 ? "unsupported" : "ok";
    input.copy.reason = input.copy.status == "ok" ? "" : "shader-time";
    input.copy.mode = "canvas_item";
    input.copy.code_bytes = static_cast<std::int64_t>(text.size());
    input.copy.hash = sha256_hex(payload->data(), payload->size());
    input.copy.payload_bytes = static_cast<std::int64_t>(payload->size());
    input.bytes = payload;
    return input;
  }
  void new_shader(std::uint64_t *rid, std::uint64_t f) {
    m_.shader_create_from_code(*rid = next_++, code(), f);
  }
  void new_multimesh(std::uint64_t *rid, std::uint64_t f) {
    m_.multimesh_create(*rid = next_++, f);
    m_.multimesh_allocate_data(*rid, 2, static_cast<int>(pick(2)), pick(2) == 0, false, pick(4) == 0, f);
    m_.multimesh_set_mesh(*rid, mesh(), f);
  }
  void new_emitter(std::uint64_t *rid, std::uint64_t f) {
    m_.particles_create(*rid = next_++, f);
    m_.particles_call(*rid, Mirror::ParticlesOp::SetMode, {.i = pick(4) == 0, .f = {}}, f);
    m_.particles_call(*rid, Mirror::ParticlesOp::SetDrawPasses, {.i = 1, .f = {}}, f);
    set_pass(*rid, f);
  }
  void set_pass(std::uint64_t rid, std::uint64_t f) {
    if (pick(2) == 0) {
      m_.particles_call(rid, Mirror::ParticlesOp::SetProcessMaterial,
                        {.rid = pick(5) == 0 ? 66 : material().id, .f = {}}, f);
    }
    m_.particles_call(rid, Mirror::ParticlesOp::SetDrawPassMesh, {.i = 0, .rid = mesh(), .f = {}}, f);
  }
  void new_viewport(std::uint64_t *rid, std::uint64_t f) {
    *rid = next_;
    next_ += 3;  // the viewport, its canvas and its render target
    m_.viewport_create(*rid, f);
    m_.canvas_create(*rid + 1, f);
    m_.viewport_attach_canvas(*rid, *rid + 1, f);
    m_.viewport_get_texture(*rid, *rid + 2, f);
  }

  rs::Mirror &m_ = rs::mirror_instance();
  Server &s_;
  std::mt19937 &random_;
  std::vector<RID> &items_, &meshes_, &materials_, &textures_;
  const rs::PayloadCopy &refused_;
  std::uint64_t next_ = 1u << 20;
  std::array<std::uint64_t, 3> shaders_{}, multimeshes_{}, emitters_{};
  std::array<std::uint64_t, 2> viewports_{};
  std::vector<std::uint64_t> proxies_;
  std::vector<rs::BasisJobPtr> jobs_;
};

struct Outcome {
  std::string digest, failure, references;
  // Item entries seen, to know that the edits reach each kind.
  std::uint64_t materials = 0, multimeshes = 0, emitters = 0, textures = 0, variants = 0;
};

Outcome run_random(Server &s, std::uint32_t seed, bool shadow, bool wide = false) {
  std::mt19937 random(seed);
  const auto pick = [&random](std::uint32_t n) { return static_cast<std::uint32_t>(random() % n); };
  g_next_rid = 1000;
  start_stream(wide);
  hooks_set_frame(0);
  auto &m = rs::mirror_instance();
  if (shadow) m.set_hc_shadow(true);
  const auto copy = image_copy();
  auto refused = copy;
  refused.status = "unsupported";
  refused.reason = "unsupported-format";
  refused.hash.clear();
  std::uint64_t next_texture = 500;
  std::vector<RID> items, meshes, materials, textures;
  const auto new_texture = [&](std::uint64_t frame) {
    const RID t{next_texture++};
    const bool bad = pick(4) == 0;
    m.texture_2d_create(t.id, bad ? refused : copy, bad ? nullptr : g_image, frame);
    return t;
  };
  for (int i = 0; i < 5; ++i) textures.push_back(new_texture(0));
  for (int i = 0; i < 4; ++i) meshes.push_back(make_mesh(s, 16, static_cast<std::uint8_t>(i)));
  for (int i = 0; i < 3; ++i) materials.push_back(s.create<kMaterialCreateSlot>());
  std::optional<WideEdits> more;
  if (wide) more.emplace(s, random, items, meshes, materials, textures, refused);
  const auto item = [&]() -> RID { return pick(40) == 0 ? RID{77} : items[pick(items.size())]; };
  const auto tex = [&]() -> RID {
    const auto k = pick(12);
    return k == 0 ? RID{0} : k == 1 ? RID{499} : textures[pick(textures.size())];
  };
  const auto record = [&](RID it, std::uint32_t style) {
    // The same style gives the same list, so an item is often re-recorded as it was.
    const auto t = textures[style % textures.size()];
    const Transform2D x = moved(static_cast<float>(style % 3));
    s.call<kAddTransform>(it, &x);
    for (std::uint32_t k = 0; k < style % 5; ++k) glyph(s, it, t, static_cast<float>(k));
    if (style % 4 == 1) {
      const RID mesh = meshes[style % meshes.size()];
      s.call<kAddMeshSlot>(it, &mesh, &x, &kWhite, t);
    }
  };
  Sha256 sha;
  rs::Captured previous;
  std::vector<rs::Captured> held;  // receivers behind by a few snapshots keep old lists alive
  bool have = false;
  Outcome out;
  for (std::uint64_t frame = 1; frame <= 400 && out.failure.empty(); ++frame) {
    hooks_set_frame(frame);
    for (std::uint32_t edits = pick(24); edits > 0; --edits) {
      if (items.size() < 6) {
        items.push_back(s.create<kItemCreate>());
        s.call<kItemParent>(items.back(), RID{2});
      }
      const Transform2D x = moved(static_cast<float>(pick(4)));
      switch (pick(24)) {
        case 0: {
          const RID it = s.create<kItemCreate>();
          s.call<kItemParent>(it, pick(3) == 0 ? RID{2} : item());
          items.push_back(it);
          break;
        }
        case 1: {
          const std::size_t at = pick(items.size());
          s.call<kFreeSlot>(items[at]);
          items.erase(items.begin() + static_cast<std::ptrdiff_t>(at));
          break;
        }
        case 2: case 3: case 4: case 5: case 6: {
          const RID it = item();
          s.call<kItemClear>(it);
          if (pick(6) != 0) record(it, pick(3) == 0 ? pick(30) : static_cast<std::uint32_t>(it.id % 30));
          break;
        }
        case 7: s.call<kItemParent>(item(), pick(5) == 0 ? RID{2} : pick(5) == 0 ? RID{88} : item()); break;
        case 8: case 9: s.call<kItemTransform>(item(), &x); break;
        case 10: { const Color c{1, 1, 1, static_cast<float>(pick(3))}; s.call<kItemModulate>(item(), &c); break; }
        case 11: case 12: s.call<kItemDrawIndex>(item(), static_cast<int>(pick(3))); break;
        case 13: s.call<kItemVisible>(item(), pick(2) == 0); break;
        case 14: s.call<kItemMaterial>(item(), pick(4) == 0 ? RID{pick(2) * 66u} : materials[pick(materials.size())]); break;
        case 15: s.call<kItemUseParentMaterial>(item(), pick(2) == 0); break;
        case 16: glyph(s, item(), tex(), 3); break;
        case 17: s.call<kAddTexture>(item(), &kUnit, tex(), false, &kWhite, false); break;
        case 18: { const RID mesh = pick(8) == 0 ? RID{66} : meshes[pick(meshes.size())];
                   s.call<kAddMeshSlot>(item(), &mesh, &x, &kWhite, tex()); break; }
        case 19: s.call<kAddRectSlot>(item(), &kUnit, &kWhite, false); break;
        case 20: case 21: {
          Bytes data(8 * (1 + pick(17)));
          std::memset(data.data(), static_cast<int>(pick(3)), data.size());
          const auto v = data.vector();
          // Drawn in the order the digest has always had: offset, surface, mesh, buffer.
          const int offset = static_cast<int>(8 * pick(3)), surface = pick(9) == 0;
          const RID mesh = meshes[pick(meshes.size())];
          if (pick(2) == 0) s.call<kMeshVertex>(mesh, surface, offset, &v);
          else s.call<kMeshAttribute>(mesh, surface, offset, &v);
          break;
        }
        case 22: {
          const std::size_t at = pick(meshes.size());
          s.call<kFreeSlot>(meshes[at]);
          meshes[at] = make_mesh(s, 16, static_cast<std::uint8_t>(pick(5)));
          break;
        }
        case 23: {
          const std::size_t at = pick(textures.size());
          s.call<kFreeSlot>(textures[at]);
          textures[at] = new_texture(frame);
          if (pick(3) == 0) {
            const std::size_t mat = pick(materials.size());
            s.call<kFreeSlot>(materials[mat]);
            materials[mat] = s.create<kMaterialCreateSlot>();
          }
          break;
        }
      }
    }
    if (more) {
      for (std::uint32_t edits = pick(8); edits > 0; --edits) more->edit(frame);
      more->before_snapshot();
    }
    if (pick(4) == 0) continue;  // hooks of several frames can fall into one snapshot
    rs::Captured now = m.snapshot(frame, frame);
    rs2::TxMeta meta;
    meta.seq = frame;
    meta.frame = frame;
    meta.base_seq = have ? previous.state.seq : 0;
    const auto bytes = rs2::encode_transaction(have ? rs2::make_patch(previous.state, now.state, meta)
                                                    : rs2::make_full(now.state, meta));
    sha.update(bytes.data(), bytes.size());
    for (const auto &entry : now.payloads) {
      sha.update(entry.first.data(), entry.first.size());
      if (entry.second != nullptr) sha.update(entry.second->data(), entry.second->size());
    }
    if (pick(3) == 0) held.push_back(previous);
    if (held.size() > 4) held.erase(held.begin());
    previous = std::move(now);
    have = true;
    if (shadow) out.failure = m.hc_shadow_failure();
    out.references = m.reference_count_difference();
    if (out.failure.empty()) out.failure = out.references;
    for (const auto &ref : previous.state.unsupported) {
      out.materials += ref.reason == rs2::UnsupportedReason::UnsupportedMaterial;
      out.multimeshes += ref.reason == rs2::UnsupportedReason::UnsupportedMultimesh;
      out.emitters += ref.reason == rs2::UnsupportedReason::UnsupportedParticles;
      out.textures += ref.reason == rs2::UnsupportedReason::UnsupportedTexture;
    }
  }
  if (more) out.variants = more->variants;
  const auto digest = sha.finish();
  out.digest = sha256_hex(digest);
  rs::adopt_resources_end();
  return out;
}

// ---- threads ---------------------------------------------------------------------------------

bool run_threads(Server &s) {
  start_stream();
  auto &m = rs::mirror_instance();
  const auto copy = image_copy();
  m.texture_2d_create(500, copy, g_image, 0);
  std::vector<std::thread> workers;
  for (std::uint32_t w = 0; w < 3; ++w) {
    workers.emplace_back([&s, w] {
      std::mt19937 random(w + 1);
      std::vector<RID> items;
      const RID mesh = make_mesh(s, 32, static_cast<std::uint8_t>(w));
      Bytes data(256);
      for (int step = 0; step < 4000; ++step) {
        if (items.size() < 8) {
          items.push_back(s.create<kItemCreate>());
          s.call<kItemParent>(items.back(), RID{2});
        }
        const RID it = items[random() % items.size()];
        s.call<kItemClear>(it);
        const Transform2D x = moved(static_cast<float>(random() % 3));
        s.call<kAddTransform>(it, &x);
        glyph(s, it, {500}, 1);
        s.call<kAddMeshSlot>(it, &mesh, &x, &kWhite, RID{500});
        data.data()[random() % 256] = static_cast<std::uint8_t>(step);
        const auto v = data.vector();
        s.call<kMeshVertex>(mesh, 0, 0, &v);
        if (random() % 16 == 0) {
          s.call<kFreeSlot>(items.back());
          items.pop_back();
        }
      }
    });
  }
  std::deque<rs::Captured> held;
  std::thread reader;
  for (std::uint64_t frame = 1; frame <= 300; ++frame) {
    hooks_set_frame(frame);
    held.push_back(m.snapshot(frame, frame));
    if (held.size() > 2) {
      if (reader.joinable()) reader.join();
      // A sender thread encodes and drops a snapshot while hooks reuse storage.
      reader = std::thread([old = std::move(held.front())]() mutable {
        (void)rs2::encode_transaction(rs2::make_full(old.state));
        for (const auto &entry : old.payloads) {
          if (entry.second != nullptr) (void)sha256_hex(entry.second->data(), entry.second->size());
        }
        old = rs::Captured();
      });
      held.pop_front();
    }
  }
  if (reader.joinable()) reader.join();
  for (auto &w : workers) w.join();
  m.snapshot(1000, 1000);
  rs::adopt_resources_end();
  return m.reference_count_difference().empty();
}

// ---- bench -----------------------------------------------------------------------------------

struct Timer {
  const char *name;
  std::vector<double> samples;
};

void run_bench(Server &s) {
  start_stream();
  auto &m = rs::mirror_instance();
  const auto copy = image_copy();
  for (std::uint64_t t = 500; t < 540; ++t) m.texture_2d_create(t, copy, g_image, 0);
  constexpr int kItems = 1700, kMeshes = 100, kText = 40;
  std::vector<RID> items, meshes, decoys;
  for (int i = 0; i < kItems; ++i) {
    items.push_back(s.create<kItemCreate>());
    s.call<kItemParent>(items.back(), i < 40 ? RID{2} : items[static_cast<std::size_t>(i / 8)]);
    s.call<kItemDrawIndex>(items.back(), i);
  }
  for (int i = 0; i < kMeshes; ++i) meshes.push_back(make_mesh(s, 180, static_cast<std::uint8_t>(i)));
  const auto text = [&](RID it, int shift) {
    s.call<kAddTransform>(it, &kIdentity);
    for (int k = 0; k < 12; ++k) glyph(s, it, {500}, static_cast<float>(k + shift));
  };
  for (int i = 0; i < kItems; ++i) {
    const RID it = items[static_cast<std::size_t>(i)];
    if (i % 3 == 0) text(it, 0);
    else s.call<kAddTexture>(it, &kUnit, RID{500 + static_cast<std::uint64_t>(i % 40)}, false, &kWhite, false);
  }
  Timer timers[] = {{"clear", {}}, {"add_set_transform", {}}, {"add_msdf", {}}, {"add_mesh", {}},
                    {"set_transform", {}}, {"set_material", {}}, {"vertex_region", {}},
                    {"attribute_region", {}}, {"create+free", {}}, {"snapshot", {}}, {"release", {}},
                    {"clear_changed", {}}};
  std::vector<Bytes> poses(8, Bytes(180 * 8)), tints(2, Bytes(180 * 12));
  for (std::size_t i = 0; i < poses.size(); ++i) std::memset(poses[i].data(), static_cast<int>(i + 1), 1440);
  for (std::size_t i = 0; i < tints.size(); ++i) std::memset(tints[i].data(), static_cast<int>(i + 1), 2160);
  std::deque<rs::Captured> held;
  for (int frame = 1; frame <= 900; ++frame) {
    hooks_set_frame(static_cast<std::uint64_t>(frame));
    const auto timed = [&](int which, int calls, auto body) {
      const auto t = Clock::now();
      body();
      if (frame > 100)
        timers[which].samples.push_back(
            std::chrono::duration<double, std::nano>(Clock::now() - t).count() / calls);
    };
    const auto at = [&](int i) { return items[static_cast<std::size_t>(i)]; };
    // Items 0..149 hold a mesh and are recorded again unchanged; the text of kText items changes.
    timed(0, 150, [&] { for (int i = 0; i < 150; ++i) s.call<kItemClear>(at(i)); });
    timed(1, 450, [&] { for (int i = 0; i < 150; ++i) for (int k = 0; k < 3; ++k) s.call<kAddTransform>(at(i), &kIdentity); });
    timed(3, 150, [&] { for (int i = 0; i < 150; ++i) s.call<kAddMeshSlot>(at(i), &meshes[static_cast<std::size_t>(i % kMeshes)], &kIdentity, &kWhite, RID{500}); });
    timed(11, kText, [&] { for (int i = 0; i < kText; ++i) s.call<kItemClear>(at(300 + i)); });
    timed(2, kText * 12, [&] { for (int i = 0; i < kText; ++i) for (int k = 0; k < 12; ++k) glyph(s, at(300 + i), {500}, static_cast<float>(k + frame % 7)); });
    timed(4, 250, [&] { const Transform2D x = moved(static_cast<float>(frame)); for (int i = 0; i < 250; ++i) s.call<kItemTransform>(at(400 + i), &x); });
    timed(5, 100, [&] { for (int i = 0; i < 100; ++i) s.call<kItemMaterial>(at(700 + i), RID{0}); });
    const auto pose = poses[static_cast<std::size_t>(frame % 8)].vector();
    timed(6, kMeshes, [&] { for (const RID mesh : meshes) s.call<kMeshVertex>(mesh, 0, 0, &pose); });
    const auto tint = tints[static_cast<std::size_t>(frame % 2)].vector();
    timed(7, kMeshes, [&] { for (const RID mesh : meshes) s.call<kMeshAttribute>(mesh, 0, 0, &tint); });
    timed(8, 20, [&] {
      for (int i = 0; i < 20; ++i) {
        const RID it = s.create<kItemCreate>();
        s.call<kFreeSlot>(it);
      }
    });
    timed(9, 1, [&] { held.push_back(m.snapshot(static_cast<std::uint64_t>(frame), static_cast<std::uint64_t>(frame))); });
    timed(10, 1, [&] { if (held.size() > 2) held.pop_front(); });
  }
  for (Timer &t : timers) {
    std::sort(t.samples.begin(), t.samples.end());
    std::printf("%s %.1f\n", t.name, t.samples[t.samples.size() / 2]);
  }
  rs::adopt_resources_end();
}
// ---- a texture first seen through texture_replace ---------------------------------------------

int g_replace_failures = 0;
void expect(bool ok, const std::string &what) {
  if (ok) return;
  ++g_replace_failures;
  std::fprintf(stderr, "FAIL %s\n", what.c_str());
}

// The last hook-log line naming `rid`, as "id version kind status"; empty when none does.
std::string logged(const std::string &lines, std::uint64_t rid) {
  const std::string key = "\"rid\":\"" + std::to_string(rid) + "\"";
  const std::size_t at = lines.rfind(key);
  if (at == std::string::npos) return "";
  const std::size_t begin = lines.rfind('\n', at) + 1;  // npos + 1 == 0 on the first line
  const std::string line = lines.substr(begin, lines.find('\n', at) - begin);
  const auto value = [&line](const std::string &name) {
    const std::size_t found = line.find("\"" + name + "\":");
    if (found == std::string::npos) return std::string("-");
    std::size_t from = found + name.size() + 3;
    const std::size_t to = line.find_first_of(",}", from);
    std::string out = line.substr(from, to - from);
    out.erase(std::remove(out.begin(), out.end(), '"'), out.end());
    return out;
  };
  return value("id") + " " + value("version") + " " + value("kind") + " " + value("status");
}

// The last hook log line naming `rid` reads `want`. True in a build that keeps no lines.
bool log_reads(const std::string &lines, std::uint64_t rid, const std::string &want) {
  return !SCENEWIRE_DEV_PATHS || logged(lines, rid) == want;
}

std::string published(const rs2::Snapshot &s, std::uint32_t id) {
  for (const auto &t : s.textures) {
    if (t.id != id) continue;
    return std::to_string(t.id) + " " + std::to_string(t.version) + " " +
           rs2::to_wire(t.kind) + " " + rs2::to_wire(t.status);
  }
  return "";
}

const rs2::MaterialEntry *material_entry(const rs2::Snapshot &s, std::uint32_t id) {
  for (const auto &m : s.materials) {
    if (m.id == id) return &m;
  }
  return nullptr;
}

enum class Order { ReplaceFirst, NameFirst };
// `Creation` is a source from before the capture, adopted with its creation content.
enum class Source { Image, Creation, Unknown, Refused };
// The target at the replacement: queued by the staged arm, already refused by a synchronous
// adoption (the fake server has no image to read), known as a material or a canvas, or null.
enum class Target { Queued, Refused, Material, Canvas, Null };

struct ReplaceRun {
  rs2::Snapshot snapshot;
  std::string lines;
  std::uint64_t target = 0, later = 0, source = 0;
  bool refused_at_replace = false;
  std::size_t queued_after_replace = 0;
  // What the replacement added to the adoption counters.
  std::uint32_t current = 0, creation = 0;
};

// A target the mirror has never seen (created before the hooks), an image source and a material
// naming the target, with adoption staged and not drained.
ReplaceRun run_replace(Server &s, Order order, bool armed, Source source_kind = Source::Image,
                       Target target_kind = Target::Queued) {
  start_stream();
  auto &m = rs::mirror_instance();
  m.set_recover(armed, true, armed);
  rs::resource_log().release();
  rs::resource_log().start(0, 1, true);
  if (!armed) {
    rs::adopt_resources_end();
  } else if (target_kind != Target::Refused) {
    rs::adopt_stage_begin(4000, 0);
  }
  ReplaceRun run;
  run.target = target_kind == Target::Null ? 0 : g_next_rid.fetch_add(1);
  run.source = g_next_rid.fetch_add(1);
  const RID target{run.target}, source{run.source};
  if (source_kind != Source::Unknown) {
    rs::PayloadCopy copy = image_copy();
    rs::PayloadPtr bytes = g_image;
    if (source_kind == Source::Refused) {
      copy.status = "unsupported";
      copy.reason = "format";
      bytes = nullptr;
    }
    if (source_kind == Source::Creation) {
      m.texture_adopt(source.id, copy, bytes, rs2::AdoptedContent::Creation, 0);
    } else {
      m.texture_2d_create(source.id, copy, bytes, 0);
    }
    rs::resource_log().texture_2d_create({}, source.id, copy);
  }
  const std::uint64_t material = 77;
  m.material_create(material, 0);
  if (target_kind == Target::Material) m.material_create(target.id, 0);
  if (target_kind == Target::Canvas) m.canvas_create(target.id, 0);
  const auto name_target = [&] {
    rs::materialize(target.id, rs::RefKind::Texture);
    rs::DecodedParam value;
    value.type = "rid";
    value.tex_rid = target.id;
    m.material_set_param(material, "picture", value, 0);
  };
  const auto replace = [&] {
    const rs::AdoptResourceStats before = rs::adopt_resource_stats();
    s.call<kReplaceSlot>(target, source);
    const rs::AdoptResourceStats after = rs::adopt_resource_stats();
    run.current = after.textures_current - before.textures_current;
    run.creation = after.textures_creation - before.textures_creation;
    run.refused_at_replace = rs::adopt_texture_refused(target.id);
  };
  if (target_kind == Target::Refused) {
    rs::materialize(target.id, rs::RefKind::Texture);
    expect(rs::adopt_texture_refused(target.id), "the synchronous adoption refuses the target");
  }
  if (order == Order::NameFirst) {
    name_target();
    replace();
    run.queued_after_replace = rs::adopt_stage_stats().pending;
  } else {
    replace();
    run.queued_after_replace = rs::adopt_stage_stats().pending;
    name_target();
  }
  if (armed) rs::adopt_frame_drain();
  run.later = s.create<kPlaceholderSlot>().id;
  run.snapshot = m.snapshot(1, 1).state;
  run.lines = rs::resource_log().take_lines();
  rs::adopt_resources_end();
  return run;
}

// The hook log holds no texture for `rid`.
bool unlogged(const std::string &lines, std::uint64_t rid) {
  const std::string entry = logged(lines, rid);
  return entry.empty() || entry[0] < '0' || entry[0] > '9';
}

bool adopted(const rs2::Snapshot &s, std::uint32_t id) {
  for (const auto &t : s.textures) {
    if (t.id == id) return t.origin == rs2::Origin::Adopted;
  }
  return false;
}

// Mirror and hook log agree on the registered target (2) and on the texture created after it (3).
void expect_registered(const ReplaceRun &run, const std::string &label) {
  // The source is texture 1 and leaves the table; the target is texture 2.
  expect(published(run.snapshot, 2) == "2 1 image ok" && adopted(run.snapshot, 2),
         label + "the mirror registers the target as adopted: '" + published(run.snapshot, 2) + "'");
#if SCENEWIRE_DEV_PATHS
  expect(logged(run.lines, run.target) == "2 1 image ok",
         label + "the hook log registers the same target: '" + logged(run.lines, run.target) + "'");
#endif
  expect(published(run.snapshot, 3) == "3 1 placeholder ok" &&
             log_reads(run.lines, run.later, "3 1 placeholder ok"),
         label + "the next texture has one ID in both: '" + published(run.snapshot, 3) + "' '" +
             logged(run.lines, run.later) + "'");
  expect(published(run.snapshot, 1).empty(), label + "the source leaves the table");
  const auto *material = material_entry(run.snapshot, 1);
  expect(material != nullptr && material->status == rs2::MaterialStatus::Ok,
         label + "the material is ok");
}

int test_replace_first(Server &s) {
  for (const Order order : {Order::ReplaceFirst, Order::NameFirst}) {
    const std::string label = order == Order::ReplaceFirst ? "replace before the material names it: "
                                                           : "material names it first: ";
    const ReplaceRun run = run_replace(s, order, true);
    expect(!run.refused_at_replace, label + "the target is not refused at the replacement");
    expect(run.queued_after_replace == 0,
           label + "the replacement takes the target out of the staged queue");
    expect_registered(run, label);
  }
  // The recovery of an already refused target registers it in both tables too.
  for (const Order order : {Order::ReplaceFirst, Order::NameFirst}) {
    const ReplaceRun run = run_replace(s, order, true, Source::Image, Target::Refused);
    expect_registered(run, order == Order::ReplaceFirst ? "refused, replaced first: "
                                                        : "refused, named first: ");
  }
  // The counters follow the content the target's entry declares.
  for (const Source source : {Source::Image, Source::Creation}) {
    const bool creation = source == Source::Creation;
    const std::string label = creation ? "a creation source: " : "a current source: ";
    const ReplaceRun run = run_replace(s, Order::ReplaceFirst, true, source);
    rs2::AdoptedContent declared = rs2::AdoptedContent::None;
    for (const auto &t : run.snapshot.textures) {
      if (t.id == 2) declared = t.adopted_content;
    }
    expect(declared == (creation ? rs2::AdoptedContent::Creation : rs2::AdoptedContent::Current),
           label + "the target declares its source's content");
    expect(run.creation == (creation ? 1u : 0u) && run.current == (creation ? 0u : 1u),
           label + "counted as current " + std::to_string(run.current) + ", creation " +
               std::to_string(run.creation));
  }
  // Exclusions: each leaves the target unregistered and the later texture's IDs in step.
  const ReplaceRun off = run_replace(s, Order::ReplaceFirst, false);
  expect(unlogged(off.lines, off.target) && published(off.snapshot, 2) == "2 1 placeholder ok" &&
             log_reads(off.lines, off.later, "2 1 placeholder ok"),
         "adoption off: the target stays unknown: '" + logged(off.lines, off.target) + "'");
  const ReplaceRun unknown = run_replace(s, Order::ReplaceFirst, true, Source::Unknown);
  expect(published(unknown.snapshot, 1) == "1 1 placeholder ok" &&
             log_reads(unknown.lines, unknown.later, "1 1 placeholder ok"),
         "unknown source: nothing is registered");
  const ReplaceRun refused = run_replace(s, Order::ReplaceFirst, true, Source::Refused);
  expect(published(refused.snapshot, 2) == "2 1 placeholder ok" &&
             log_reads(refused.lines, refused.later, "2 1 placeholder ok"),
         "unsupported source: nothing is registered: '" + published(refused.snapshot, 2) + "'");
  const ReplaceRun other =
      run_replace(s, Order::ReplaceFirst, true, Source::Image, Target::Material);
  expect(unlogged(other.lines, other.target) && published(other.snapshot, 2) == "2 1 placeholder ok" &&
             log_reads(other.lines, other.later, "2 1 placeholder ok"),
         "a target known as a material stays as it is: '" + logged(other.lines, other.target) + "'");
  for (const Target kind : {Target::Canvas, Target::Null}) {
    const ReplaceRun run = run_replace(s, Order::ReplaceFirst, true, Source::Image, kind);
    const std::string label = kind == Target::Canvas ? "a canvas target: " : "a null target: ";
    expect(unlogged(run.lines, run.target) && published(run.snapshot, 2) == "2 1 placeholder ok",
           label + "the mirror registers no texture: '" + published(run.snapshot, 2) + "'");
#if SCENEWIRE_DEV_PATHS
    expect(logged(run.lines, run.later) == "2 1 placeholder ok",
           label + "the next texture has ID 2 in the hook log: '" + logged(run.lines, run.later) +
               "' target '" + logged(run.lines, run.target) + "'");
#endif
  }
  return g_replace_failures;
}


// --- meshes a canvas draws a converted surface of (rs_mesh_payload.h) ---------------------

struct MeshData {
  std::vector<std::uint8_t> vertex, attribute, index;
};

// `vertices` vertices as the engine lays them out: 3D with normal, tangent, colour, UV and UV2, or
// the 2D surface of the same mesh, with colour and UV alone. An index over the first three.
MeshData mesh_data(std::uint32_t vertices, bool flat) {
  MeshData d;
  const auto put = [](std::vector<std::uint8_t> *out, std::uint8_t value, std::size_t n) {
    out->insert(out->end(), n, value);
  };
  for (std::uint32_t v = 0; v < vertices; ++v) {
    const float xyz[3] = {static_cast<float>(v), static_cast<float>(2 * v), flat ? 0.0f : 5.0f};
    const auto *bytes = reinterpret_cast<const std::uint8_t *>(xyz);
    d.vertex.insert(d.vertex.end(), bytes, bytes + (flat ? 8 : 12));
  }
  if (!flat) put(&d.vertex, 0x5A, std::size_t{vertices} * 8);
  for (std::uint32_t v = 0; v < vertices; ++v) {
    put(&d.attribute, static_cast<std::uint8_t>(v), 4);
    put(&d.attribute, static_cast<std::uint8_t>(v + 1), 8);
    if (!flat) put(&d.attribute, 0x33, 8);
  }
  d.index = {0, 0, 1, 0, 2, 0};
  return d;
}

constexpr std::uint64_t kFlatFormat =
    (1u << 0) | (1u << 3) | (1u << 4) | (1u << 12) | (1ull << 25) | (1ull << 35);
constexpr std::uint64_t kDeepFormat = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) |
                                      (1u << 5) | (1u << 12) | (1ull << 35);

RID add_mesh(Server &s, const MeshData &d, std::uint32_t vertices, std::uint64_t format,
             int *large_allocations = nullptr, Bytes *skin = nullptr) {
  Bytes vertex(d.vertex.size()), attribute(d.attribute.size()), index(d.index.size());
  std::memcpy(vertex.data(), d.vertex.data(), d.vertex.size());
  std::memcpy(attribute.data(), d.attribute.data(), d.attribute.size());
  std::memcpy(index.data(), d.index.data(), d.index.size());
  SurfaceDataPrefix sd{};
  sd.primitive = 3;
  sd.format = format;
  sd.vertex_data = vertex.vector();
  sd.attribute_data = attribute.vector();
  sd.index_data = index.vector();
  if (skin != nullptr) sd.skin_data = skin->vector();
  sd.vertex_count = vertices;
  sd.index_count = 3;
  sd.aabb = {{0, 0, (format & (1ull << 25)) != 0 ? 0.0f : 5.0f},
             {static_cast<float>(vertices), static_cast<float>(2 * vertices),
              (format & (1ull << 25)) != 0 ? 0.0f : 0.5f}};
  const RID mesh = s.create<kMeshCreateSlot>();
  g_large_allocations = 0;
  g_large_bytes = large_allocations != nullptr ? std::size_t{vertices} * 8 : 0;
  s.call<kMeshSurface>(mesh, static_cast<const SurfaceDataPrefix *>(&sd));
  g_large_bytes = 0;
  if (large_allocations != nullptr) *large_allocations = g_large_allocations;
  return mesh;
}

void start_mesh_stream() {
  start_stream();
  rs::mirror_instance().set_dynamic_hash_readers(true, true);
  rs::resource_log().release();
  rs::resource_log().start(0, 1, true);
}

// The old allocation puts two 32-bit words immediately before the first element.
template <typename T, size_t N>
struct Array411 {
  uint32_t refs = 1, count = N;
  T data[N]{};
  Vector<T> vector() const { return {0, data}; }
};

int test_surfaces_411() {
  const int before = g_replace_failures;
  select_engine_profile(kGodot411);
  Calibration calib;
  for (const auto &slot : kGodot411Slots) calib.slots.emplace_back(slot.name, slot.slot);
  HookPlan plan;
  expect(hooks_plan(calib, &plan), "plan both 4.1.1 mesh calls");
  const auto hook = [&](const char *name, auto fn) {
    for (const auto &r : plan.replacements) {
      if (r.index != static_cast<size_t>(calib.slot(name))) continue;
      *r.original_out = reinterpret_cast<void *>(fn);
      return reinterpret_cast<decltype(fn)>(r.hook);
    }
    return decltype(fn){};
  };
  const auto create = hook("mesh_create_from_surfaces",
                           +[](void *, const Vector<SurfaceData411> *, int32_t) { return RID{71}; });
  const auto add = hook("mesh_add_surface", +[](void *, RID, const SurfaceData411 *) {});
  expect(create && add, "4.1.1 mesh callbacks present");
  hooks_attachment_open();
  start_mesh_stream();
  Array411<uint8_t, 24> vertices;
  constexpr uint32_t format = (1u << 25) | 1u;
  Array411<SurfaceData411, 2> surfaces;
  for (auto &surface : surfaces.data) {
    surface.primitive = 0;
    surface.format = format;
    surface.vertex_data = vertices.vector();
    surface.vertex_count = 3;
  }
  auto &second = surfaces.data[1];
  second.primitive = 3;
  second.aabb.size = {9, 7, 0};
  second.material = RID{123};
  const auto vector = surfaces.vector();
  if (create) create(nullptr, &vector, 0);
  rs::mirror_instance().mesh_create(72, 1);
  if (add) {
    add(nullptr, RID{72}, &surfaces.data[0]);
    add(nullptr, RID{72}, &second);
  }
  const auto snapshot = rs::mirror_instance().snapshot(1, 1).state;
  expect(snapshot.meshes.size() == 2, "two 4.1.1 mesh paths");
  const auto bytes = rs::encode_payload(3, format, 3, 0, {{}, {9, 7, 0}}, {},
                                        vertices.data, sizeof(vertices.data), nullptr, 0,
                                        nullptr, 0, nullptr, 0);
  for (const auto &mesh : snapshot.meshes) {
    expect(mesh.surfaces.size() == 2 && mesh.surfaces[0].hash != mesh.surfaces[1].hash &&
               mesh.surfaces[1].format == format &&
               mesh.surfaces[1].hash == sha256_hex(bytes.data(), bytes.size()),
           "second 4.1.1 surface has its own format, bounds, zero UV scale and vertex bytes");
  }
  rs::resource_log().take_lines();
  rs::adopt_resources_end();
  select_engine_profile(kGodot451);
  return g_replace_failures - before;
}

template <Slot S>
void update(Server &s, RID mesh, int offset, const std::uint8_t *data, std::size_t size) {
  Bytes bytes(size);
  std::memcpy(bytes.data(), data, size);
  const Vector<std::uint8_t> vector = bytes.vector();
  s.call<S>(mesh, 0, offset, &vector);
}

// A canvas shader's skin data is one buffer of bones and weights, and a decoder expects it only of
// a surface with both.
int test_lone_skin_bit(Server &s) {
  const int before = g_replace_failures;
  constexpr std::uint32_t kVertices = 3;
  constexpr std::uint64_t kUv2 = 1u << 5, kBones = 1u << 10, kWeights = 1u << 11;
  start_mesh_stream();
  MeshData d = mesh_data(kVertices, true);
  d.attribute.assign(std::size_t{kVertices} * 20, 0x11);  // colour, UV and UV2
  for (const std::uint64_t bits : {kBones, kWeights, kBones | kWeights}) {
    Bytes skin(std::size_t{kVertices} * (bits == (kBones | kWeights) ? 16 : 8));
    add_mesh(s, d, kVertices, kFlatFormat | kUv2 | bits, nullptr, &skin);
  }
  const rs2::Snapshot snapshot = rs::mirror_instance().snapshot(1, 1).state;
  expect(snapshot.meshes.size() == 3, "three meshes");
  if (snapshot.meshes.size() == 3) {
    for (std::size_t i = 0; i < 2; ++i) {
      const auto &mesh = snapshot.meshes[i];
      expect(mesh.status == rs2::MeshStatus::Unsupported && mesh.has_reason &&
                 mesh.reason == rs2::MeshReason::MeshFormat && mesh.surfaces.empty(),
             std::string(i == 0 ? "bones" : "weights") + " alone: refused as mesh-format");
    }
    expect(snapshot.meshes[2].status == rs2::MeshStatus::Ok &&
               snapshot.meshes[2].surfaces.size() == 1,
           "bones and weights together: ok");
  }
  rs::resource_log().take_lines();
  rs::adopt_resources_end();
  return g_replace_failures - before;
}

int test_converted_meshes(Server &s) {
  const int before = g_replace_failures;
  constexpr std::uint32_t kVertices = 4096;  // odd counts are rs_mesh_payload_test's
  const MeshData flat = mesh_data(kVertices, true), deep = mesh_data(kVertices, false);
  start_mesh_stream();
  int flat_copies = 0, deep_copies = 0;
  const RID flat_mesh = add_mesh(s, flat, kVertices, kFlatFormat, &flat_copies);
  const RID deep_mesh = add_mesh(s, deep, kVertices, kDeepFormat, &deep_copies);
  // The kept vertex and attribute buffers, the encoded payload and the payload's shared bytes,
  // whichever way the surface came.
  expect(flat_copies == 4, "a surface accepted today allocates its data " +
                               std::to_string(flat_copies) + " times");
  expect(deep_copies == flat_copies,
         "a converted surface allocates its data " + std::to_string(deep_copies) + " times");

  auto &m = rs::mirror_instance();
  const auto entries = [&m] {
    const rs2::Snapshot snapshot = m.snapshot(1, 1).state;
    std::vector<rs2::MeshEntry> out;
    for (const auto &entry : snapshot.meshes) out.push_back(entry);
    return out;
  };
  const auto same = [&](const std::string &label) {
    const auto meshes = entries();
    const bool ok = meshes.size() == 2 && meshes[0].status == rs2::MeshStatus::Ok &&
                    meshes[1].status == rs2::MeshStatus::Ok && meshes[0].surfaces.size() == 1 &&
                    meshes[1].surfaces.size() == 1;
    expect(ok, label + ": both meshes are ok");
    if (!ok) return std::string();
    const auto &a = meshes[0].surfaces[0];
    const auto &b = meshes[1].surfaces[0];
    expect(a.hash == b.hash && a.payload_bytes == b.payload_bytes && a.format == b.format,
           label + ": the converted surface is the 2D surface's payload");
    return a.hash;
  };
  const std::string created = same("created");
  const std::vector<std::uint8_t> raw = rs::encode_payload(
      3, kFlatFormat, kVertices, 3,
      {{0, 0, 0}, {static_cast<float>(kVertices), static_cast<float>(2 * kVertices), 0}}, {},
      flat.vertex.data(), flat.vertex.size(), flat.attribute.data(), flat.attribute.size(), nullptr,
      0, flat.index.data(), flat.index.size());
  const auto first = entries();
  expect(!first.empty() && first[0].surfaces.size() == 1 &&
             first[0].surfaces[0].hash == sha256_hex(raw.data(), raw.size()),
         "a surface accepted today holds the engine's own bytes");

  // Whole vertices: two positions, then the whole vertex buffer (positions and normals), then two
  // attribute elements.
  const float moved_xy[4] = {100, 101, 102, 103};
  const float moved_xyz[6] = {100, 101, 9, 102, 103, 9};
  update<kMeshVertex>(s, flat_mesh, 8, reinterpret_cast<const std::uint8_t *>(moved_xy), 16);
  update<kMeshVertex>(s, deep_mesh, 12, reinterpret_cast<const std::uint8_t *>(moved_xyz), 24);
  const std::string moved_hash = same("two positions");
  expect(moved_hash != created, "two positions: the payload changed");
  update<kMeshVertex>(s, flat_mesh, 0, flat.vertex.data(), flat.vertex.size());
  update<kMeshVertex>(s, deep_mesh, 0, deep.vertex.data(), deep.vertex.size());
  expect(same("the whole vertex buffer") == created, "the whole vertex buffer: restored");
  const MeshData other = mesh_data(3, true), other_deep = mesh_data(3, false);
  update<kMeshAttribute>(s, flat_mesh, 2 * 12, other.attribute.data(), 24);
  update<kMeshAttribute>(s, deep_mesh, 2 * 20, other_deep.attribute.data(), 40);
  expect(same("two attribute elements") != created, "two attribute elements: the payload changed");

  // Part of a vertex: the surface accepted today takes it; the converted one is refused from then
  // on, in the mirror and the hook log alike.
  const std::uint8_t four[4] = {1, 2, 3, 4};
  const auto before_partial = entries();
  update<kMeshVertex>(s, flat_mesh, 4, four, 4);
  update<kMeshVertex>(s, deep_mesh, 4, four, 4);
  const auto refused = entries();
  if (refused.size() == 2 && before_partial.size() == 2) {
    expect(refused[0].status == rs2::MeshStatus::Ok &&
               refused[0].surfaces[0].hash != before_partial[0].surfaces[0].hash,
           "a partial write of an accepted surface lands");
    expect(refused[1].status == rs2::MeshStatus::Unsupported && refused[1].has_reason &&
               refused[1].reason == rs2::MeshReason::MeshFormat &&
               refused[1].surfaces.empty() &&
               refused[1].version == before_partial[1].version + 1,
           "a partial write of a converted surface refuses it");
  }
  update<kMeshVertex>(s, deep_mesh, 0, deep.vertex.data(), deep.vertex.size());
  const auto after = entries();
  expect(after.size() == 2 && after[1].status == rs2::MeshStatus::Unsupported &&
             after[1].version == refused[1].version + 1,
         "a refused surface stays refused");
#if SCENEWIRE_DEV_PATHS
  const std::string lines = rs::resource_log().take_lines();
  expect(after.size() == 2 && logged(lines, deep_mesh.id) == std::to_string(after[1].id) + " " +
                                  std::to_string(after[1].version) + " mesh unsupported",
         "the hook log agrees: " + logged(lines, deep_mesh.id));
#endif
  rs::adopt_resources_end();
  return g_replace_failures - before;
}

// Drive the fork's real slot numbers with a dummy server. A lean creator
// must still synthesize a RID, but never seed the streaming mirror.
int test_skeletons() {
  int failed = 0;
  const auto check = [&](bool ok, const char *what) {
    if (!ok) {
      std::fprintf(stderr, "FAIL skeletons %s\n", what);
      ++failed;
    }
  };
  const auto calibration = [](const EngineProfile &profile) {
    select_engine_profile(profile);
    Calibration c;
    for (std::size_t i = 0; i < profile.slot_total; ++i)
      c.slots.emplace_back(profile.slots[i].name, profile.slots[i].slot);
    return c;
  };
  const auto check_methods = [&](int version, bool fork) {
    auto counts = hooks_method_counts();
    std::erase_if(counts, [](const auto &p) { return !p.first.starts_with("skeleton_"); });
    const bool common = version == 2;
    for (const char *name : {"skeleton_create", "skeleton_allocate_data",
                             "skeleton_bone_set_transform_2d", "skeleton_set_base_transform_2d"})
      check(counts.contains(name) == common, name);
    check(counts.contains("skeleton_set_bone_transforms_2d") == (common && fork),
          "only the fork lists the batch hook under version 2");
    check(counts.size() == (common ? (fork ? 5u : 4u) : 0u), "installed skeleton count");
  };
  auto c = calibration(kGodot472);
  HookPlan plan;
  hooks_set_canvas2d(2);
  hooks_plan(c, &plan);
  check(hooks_canvas2d_refusal(false, false).empty(), "official needs no batch");
  check(hooks_canvas2d_refusal(true, false).find("GRC_PREDRAW_PUMP") != std::string::npos,
        "headless requires pump");
  check_methods(2, false);
  // No real server is installed here. Reaching the clear-color read means the pump passed.
  g_state.pump = true;
  for (int version : {1, 2}) {
    hooks_set_canvas2d(version);
    hooks_plan(c, &plan);
    g_rearm.canvas2d = version;
    for (bool headless : {false, true}) {
      g_state.display_server = headless ? "headless" : "x11";
      for (bool connected : {false, true}) {
        g_state.pump_connected = connected;
        const auto reason = open_canvas2d();
        check(version == 2 && headless && !connected
                  ? reason.find("predraw-pump") != std::string::npos
                  : reason == "canvas2d-clear-color-unavailable",
              "only headless version 2 requires a connected pre-draw pump");
      }
    }
  }
  g_state.pump = g_state.pump_connected = false;
  g_state.display_server.clear();
  g_rearm.canvas2d = 0;
  c = calibration(kGodot472Fork);
  auto before_lights = c;
  std::erase_if(before_lights.slots, [](const auto &p) {
    return (p.first.starts_with("canvas_light_") && p.first != "canvas_light_attach_to_canvas") ||
           p.first == "canvas_item_set_light_mask";
  });
  for (int version : {0, 1, 2}) {
    hooks_set_canvas2d(version);
    hooks_plan(before_lights, &plan);
    check(plan.missing_required.empty(), "pre-light calibration needs no new hooks");
    check(hooks_canvas2d_refusal(true, true).empty(), "pre-light calibration works through version 2");
    if (version) check(hooks_canvas2d_planned(), "pre-light calibration can stream canvas2d");
  }
  auto old = c;
  std::erase_if(old.slots, [](const auto &p) { return p.first.starts_with("skeleton_"); });
  for (int version : {0, 1, 2}) {
    hooks_set_canvas2d(version);
    hooks_plan(old, &plan);
    if (version < 2) check_methods(version, true);
    const auto why = hooks_canvas2d_refusal(true, true);
    check(version == 2 ? why == "canvas2d-hooks-unavailable: skeleton_create" : why.empty(),
          "old calibration");
    if (version == 1) check(hooks_canvas2d_planned(), "version one");
  }
  auto missing = c;
  std::erase_if(missing.slots, [](const auto &p) { return p.first == "skeleton_set_bone_transforms_2d"; });
  hooks_plan(missing, &plan);
  check(hooks_canvas2d_refusal(true, true) ==
        "canvas2d-hooks-unavailable: skeleton_set_bone_transforms_2d", "missing batch");
  hooks_plan(c, &plan);
  check_methods(2, true);
  check(hooks_canvas2d_planned() && c.slot("skeleton_set_bone_transforms_2d") == 141, "fork batch");
  std::vector<void *> table(kGodot472Fork.slot_count);
  void *lean = nullptr;
  struct Dummy {
    std::uint64_t last = 0;
    int batches = 0;
    static RID create(void *) { return {}; }
    static void allocate(void *p, RID rid, int, bool) { static_cast<Dummy *>(p)->last = rid.id; }
    static void single(void *, RID, int, const Transform2D *) {}
    static void base(void *, RID, const Transform2D *) {}
    static void batch(void *p, RID rid, const Vector<int> *, const Vector<float> *) {
      auto *self = static_cast<Dummy *>(p);
      self->last = rid.id;
      ++self->batches;
    }
    static void attach(void *p, RID, RID rid) { static_cast<Dummy *>(p)->last = rid.id; }
    static void free(void *p, RID rid) { static_cast<Dummy *>(p)->last = rid.id; }
  } dummy;
  const auto bind = [&](const char *name, auto fn) {
    const auto index = static_cast<std::size_t>(c.slot(name));
    for (const auto &slot : plan.replacements) {
      if (slot.index != index) continue;
      *slot.original_out = reinterpret_cast<void *>(fn);
      table[index] = slot.hook;
      if (std::string_view(name) == "skeleton_create" && slot.standby) lean = slot.lean_hook;
    }
    return reinterpret_cast<decltype(fn)>(table.at(index));
  };
  auto create = bind("skeleton_create", &Dummy::create);
  auto allocate = bind("skeleton_allocate_data", &Dummy::allocate);
  auto single = bind("skeleton_bone_set_transform_2d", &Dummy::single);
  auto base = bind("skeleton_set_base_transform_2d", &Dummy::base);
  auto batch = bind("skeleton_set_bone_transforms_2d", &Dummy::batch);
  auto attach = bind("canvas_item_attach_skeleton", &Dummy::attach);
  auto release = bind("free", &Dummy::free);
  if (!lean || !create || !allocate || !single || !base || !batch || !attach || !release) return failed + 1;
  auto &shim = rs::skeleton_shim();
  start_stream();
  auto &mirror = rs::mirror_instance();
  hooks_set_canvas2d(2);
  hooks_attachment_open();
  check(!create(&dummy).id, "off passes through null");
  shim.configure(true);
  auto standby = reinterpret_cast<decltype(create)>(lean)(&dummy);
  allocate(&dummy, standby, 1, true);
  check(standby.id && mirror.skeleton_pose(standby.id).empty(), "unseen standby allocation");
  auto other = create(&dummy);
  allocate(&dummy, other, 3, false);
  check(other.id && dummy.last == other.id && mirror.skeleton_pose(other.id).empty(), "3D");
  shim.configure(true);
  auto rid = create(&dummy);
  check(rid.id != other.id && rid.id != standby.id, "rearm");
  allocate(&dummy, rid, 4, true);
  single(&dummy, rid, 3, &kIdentity);
  allocate(&dummy, rid, 4, true);
  check(mirror.skeleton_pose(rid.id).at(24) == 1, "repeat allocation retains pose");
  // CowData in 4.7.2 stores its size at byte 16 and elements at byte 32.
  struct { std::uint64_t header[4]; int data[3]; } indices{{1, 3, 3, 0}, {3, 8, 1}};
  struct { std::uint64_t header[4]; float data[18]; } transforms{
      {1, 18, 18, 0}, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18}};
  Vector<int> bones{0, indices.data};
  Vector<float> values{0, transforms.data};
  batch(&dummy, rid, &bones, &values);
  transforms.header[2] = 12;
  transforms.data[0] = -1;
  batch(&dummy, rid, &bones, &values);
  check(dummy.batches == 2 && dummy.last == rid.id, "forward both batches");
  const std::vector<float> expected{1,0,0,1,0,0, 0,0,0,0,0,0, 13,14,15,16,17,18,
                                    0,0,0,0,0,0, 1,2,3,4,5,6};
  check(mirror.skeleton_pose(rid.id) == expected, "mixed order, correction, range, gap, short batch");
  mirror.canvas_item_create(42, 1);
  mirror.set_parent(42, 2, 1);
  attach(&dummy, RID{42}, rid);
  check(dummy.last == rid.id, "attachment forwarded");
  const auto published = mirror.snapshot(1, 1).state;
  check(published.skeletons.size() == 1 && published.skeletons.front().floats == expected &&
        published.items.size() == 1 && published.items[0].skeleton == published.skeletons[0].id,
        "batch pose published");
  for (auto unknown : {standby, other, RID{1001}}) {
    attach(&dummy, RID{42}, unknown);
    const auto unsupported = mirror.snapshot(2, 2).state;
    check(unsupported.skeletons.empty() && unsupported.items.size() == 1 &&
          !unsupported.items[0].skeleton, "unseen or 3D attachment has no skeleton key");
  }
  attach(&dummy, RID{42}, rid);
  allocate(&dummy, rid, 1, true);
  check(mirror.skeleton_pose(rid.id) == std::vector<float>({1,0,0,1,0,0,0,0,0,0,0,0}), "resize");
  const auto pose_id = published.skeletons.at(0).id;
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const float inf = std::numeric_limits<float>::infinity();
  std::uint64_t seq = 2;
  const auto snapshot = [&]() {
    ++seq;
    return mirror.snapshot(seq, seq).state;
  };
  single(&dummy, rid, 0, &kIdentity);
  auto good = snapshot();
  const auto invalid = [&](const auto &write, const auto &repair, const char *what) {
    write();
    const auto bad = snapshot();
    const auto drop = rs2::make_patch(good, bad);
    check(bad.skeletons.empty() && bad.items.size() == 1 && !bad.items[0].skeleton &&
          drop.skeletons.empty() && drop.removed_skeletons == std::vector<std::uint32_t>{pose_id} &&
          drop.items.size() == 1 && !drop.items[0].state.skeleton &&
          drop.unsupported.size() == 1 && drop.unsupported[0].has_item &&
          drop.unsupported[0].item == bad.items[0].id &&
          drop.unsupported[0].op == "canvas_item_attach_skeleton" &&
          drop.unsupported[0].reason == rs2::UnsupportedReason::UnsupportedState, what);
    repair();
    const auto restored = snapshot();
    const auto patch = rs2::make_patch(bad, restored);
    check(patch.unsupported.empty() && patch.items.size() == 1 &&
          patch.items[0].state.skeleton == pose_id && patch.skeletons.size() == 1 &&
          patch.skeletons[0].id == pose_id &&
          patch.skeletons[0].floats == good.skeletons.at(0).floats, "full pose restored by patch");
    good = restored;
  };
  indices.header[2] = 1;
  indices.data[0] = 0;
  transforms.header[2] = 6;
  for (float bad : {nan, inf}) {
    auto t = kIdentity;
    t.columns[2].x = bad;
    invalid([&] { single(&dummy, rid, 0, &t); }, [&] { single(&dummy, rid, 0, &kIdentity); },
            "nonfinite bone");
    const auto batch_one = [&](const Transform2D &value) {
      std::memcpy(transforms.data, &value, sizeof(value));
      batch(&dummy, rid, &bones, &values);
    };
    invalid([&] { batch_one(t); }, [&] { batch_one(kIdentity); }, "nonfinite batch");
    invalid([&] { base(&dummy, rid, &t); }, [&] { base(&dummy, rid, &kIdentity); },
            "nonfinite base");
  }
  auto provisional = kIdentity;
  provisional.columns[0].y = nan;
  single(&dummy, rid, 0, &provisional);
  single(&dummy, rid, 0, &kIdentity);
  const auto corrected = rs2::make_patch(good, snapshot());
  check(corrected.items.empty() && corrected.skeletons.empty() &&
        corrected.removed_skeletons.empty() && corrected.unsupported.empty(),
        "same-frame correction leaves no trace");
  single(&dummy, rid, 0, &provisional);
  base(&dummy, rid, &provisional);
  allocate(&dummy, rid, 2, true);
  check(snapshot().skeletons.empty(), "reallocation preserves a nonfinite base");
  base(&dummy, rid, &kIdentity);
  auto resized = snapshot();
  check(resized.skeletons.size() == 1 && resized.skeletons[0].id == pose_id &&
        resized.skeletons[0].floats.size() == 18 && resized.unsupported.empty() &&
        std::all_of(resized.skeletons[0].floats.begin() + 6, resized.skeletons[0].floats.end(),
                    [](float f) { return f == 0; }), "reallocation clears bad bones");
  single(&dummy, rid, 0, &provisional);
  allocate(&dummy, rid, 1, true);
  check(snapshot().items[0].skeleton == pose_id, "resize alone restores a valid skeleton");
  // The region write moves a point without changing the stored AABB.
  // A cached turn grid from the first publication would lose this rotation.
  rs::MeshSurfaceInput surface;
  surface.copy.status = "ok";
  surface.copy.format = rs::kArrayFlagUse2dVertices | rs::kArrayFormatVertex |
                        rs::kArrayFormatBones | rs::kArrayFormatWeights;
  surface.copy.primitive = 3;
  surface.copy.vertex_count = 3;
  surface.copy.index_count = 0;
  constexpr std::size_t vertex = 12 + 40;
  auto payload = std::make_shared<rs::PayloadBytes>(std::vector<std::uint8_t>(vertex + 3 * 24));
  std::memcpy(payload->data(), rs::kMeshPayloadMagic, 8);
  std::memset(payload->data() + vertex + 24 + 8, 0xff, 2);
  surface.bytes = payload;
  mirror.mesh_create(60, 2);
  mirror.mesh_add_surface(60, surface, 2);
  mirror.add_mesh(42, 60, rs2::kIdentityXform, {1,1,1,1}, 0, 2);
  mirror.set_skeleton_grids({64, 16384});
  const float small_turn[6] = {1, 1.f/262144, 0, 1, 0, 0};
  const int first = 0;
  mirror.skeleton_bones(rid.id, &first, small_turn, 1);
  check(snapshot().skeletons.at(0).floats[7] == 0, "initial coarse grid");
  mirror.set_viewports(true);
  for (std::uint64_t viewport : {71, 72}) {
    mirror.viewport_create(viewport, seq);
    mirror.viewport_attach_canvas(viewport, 2, seq);
  }
  mirror.viewport_set_canvas_transform(71, 2, {4,0,0,4,0,0}, seq);
  mirror.viewport_set_canvas_transform(72, 2, {2,0,0,2,0,0}, seq);
  mirror.viewport_set_global_canvas_transform(72, {16,0,0,16,0,0}, seq);
  const float translation[6] = {1, 0, 0, 1, 0.007f, 0.003f};
  mirror.skeleton_bones(rid.id, &first, translation, 1);
  const auto shared = snapshot();
  const auto &rounded = shared.skeletons.at(0).floats;
  check(shared.viewports.size() == 2 &&
        std::hypot(rounded[10] - translation[4], rounded[11] - translation[5]) * 32 <= 0.125,
        "rounding covers the largest viewport global times canvas stretch");
  mirror.skeleton_bones(rid.id, &first, small_turn, 1);
  const float far = 20000;
  rs::MeshRegionWrite write{vertex, reinterpret_cast<const std::uint8_t *>(&far), sizeof(far)};
  mirror.mesh_surface_update_region(60, "mesh_surface_update_vertex_region", 0, true, &write, 4);
  check(snapshot().skeletons.at(0).floats[7] == small_turn[1],
        "region invalidates point bounds");
  for (RID id : {rid, rid, RID{999}}) {
    dummy.last = 0;
    release(&dummy, id);
    check(dummy.last == id.id && mirror.skeleton_pose(rid.id).empty(), "free forwarded");
  }
  shim.configure(false);
  hooks_set_canvas2d(0);
  select_engine_profile(kGodot451);
  return failed;
}

struct LightForwardProbe {
  std::vector<std::uint8_t> args;
  template <typename T> void append(T value) {
    const auto *bytes = reinterpret_cast<const std::uint8_t *>(&value);
    args.insert(args.end(), bytes, bytes + sizeof(value));
  }
  static RID create(void *p) {
    static_cast<LightForwardProbe *>(p)->append(std::uint64_t{702});
    return RID{702};
  }
  template <typename... Args> static void setter(void *p, RID rid, Args... values) {
    auto &self = *static_cast<LightForwardProbe *>(p);
    self.args.clear();
    self.append(rid.id);
    (self.append(values), ...);
  }
};

int test_lights() {
  int failed = 0;
  const auto check = [&](bool ok, const char *what) {
    if (!ok) {
      std::fprintf(stderr, "FAIL lights %s\n", what);
      ++failed;
    }
  };
  select_engine_profile(kGodot472);
  Calibration c;
  for (std::size_t i = 0; i < kGodot472.slot_total; ++i)
    c.slots.emplace_back(kGodot472.slots[i].name, kGodot472.slots[i].slot);
  const auto light_hook = [](const auto &p) {
    return (p.first.starts_with("canvas_light_") && p.first != "canvas_light_attach_to_canvas") ||
           p.first == "canvas_item_set_light_mask";
  };
  auto old = c;
  std::erase_if(old.slots, light_hook);
  for (int version : {0, 1, 2, 3}) {
    hooks_set_canvas2d(version);
    HookPlan plan;
    hooks_plan(c, &plan);
    auto methods = hooks_method_counts();
    std::erase_if(methods, [&](const auto &p) { return !light_hook(p); });
    check(methods.size() == (version == 3 ? 16u : 0u), "only version 3 hooks lights");
    hooks_plan(old, &plan);
    const std::string why = hooks_canvas2d_refusal(true, true);
    check(version == 3 ? why == "canvas2d-hooks-unavailable: canvas_light_create" : why.empty(),
          "old calibration");
    for (const std::string name : {"viewport_attach_canvas", "viewport_remove_canvas"}) {
      auto missing = c;
      std::erase_if(missing.slots, [&](const auto &slot) { return slot.first == name; });
      hooks_plan(missing, &plan);
      check(hooks_canvas2d_refusal(true, true) ==
                (version == 3 ? "canvas2d-hooks-unavailable: " + name : ""),
            name.c_str());
    }
    if (version == 3) {
      for (const auto &missing_hook : c.slots) {
        if (!light_hook(missing_hook)) continue;
        auto missing = c;
        std::erase_if(missing.slots, [&](const auto &slot) {
          return slot.first == missing_hook.first;
        });
        hooks_plan(missing, &plan);
        check(hooks_canvas2d_refusal(true, true) ==
              "canvas2d-hooks-unavailable: " + missing_hook.first,
              "each missing light slot names its call");
      }
      hooks_plan(c, &plan);
      check(hooks_canvas2d_refusal(true, false).find("GRC_PREDRAW_PUMP") != std::string::npos,
            "headless version 3 requires pump");
      check(hooks_canvas2d_refusal(true, true).empty(), "headless with pump");
      g_rearm.canvas2d = 3;
      g_state.display_server = "headless";
      g_state.pump_connected = false;
      check(open_canvas2d() == "canvas2d-predraw-pump-not-connected", "open refuses disconnected pump");
      g_rearm.canvas2d = 0;
      g_state.display_server.clear();
    }
  }
  hooks_set_canvas2d(3);
  HookPlan forward_plan;
  hooks_plan(c, &forward_plan);
  const auto bind = [&](const char *name, auto fn) {
    const auto index = static_cast<std::size_t>(c.slot(name));
    for (const auto &slot : forward_plan.replacements) {
      if (slot.index == index) {
        *slot.original_out = reinterpret_cast<void *>(fn);
        return reinterpret_cast<decltype(fn)>(slot.hook);
      }
    }
    return static_cast<decltype(fn)>(nullptr);
  };
  LightForwardProbe probe;
  start_stream();
  hooks_set_canvas2d(3);
  auto &hook_mirror = rs::mirror_instance();
  hook_mirror.set_root(1, 2, rs2::kIdentityXform);
  hooks_attachment_open();
  const auto create = bind("canvas_light_create", &LightForwardProbe::create);
  check(create && create(&probe).id == 702, "engine create RID forwarded intact");
  const RID rid{702};
  const auto forward = [&]<typename... Args>(const char *name, RID target, Args... args) {
    const auto thunk = bind(name, &LightForwardProbe::setter<Args...>);
    LightForwardProbe expected;
    expected.append(target.id);
    (expected.append(args), ...);
    probe.args.clear();
    if (thunk) thunk(&probe, target, args...);
    check(thunk && probe.args == expected.args, name);
  };
  hook_mirror.canvas_item_create(703, 1);
  hook_mirror.set_parent(703, 2, 1);
  const Transform2D transform{{{0,2}, {-3,0}, {5,6}}};
  const Vector2 offset{4,-8};
  const Color color{.25f,.5f,.75f,1};
  forward("canvas_light_attach_to_canvas", rid, RID{2});
  forward("canvas_light_set_mode", rid, 0);
  forward("canvas_light_set_enabled", rid, true);
  forward("canvas_light_set_texture_scale", rid, 1.5f);
  forward("canvas_light_set_transform", rid, &transform);
  forward("canvas_light_set_texture", rid, RID{704});
  forward("canvas_light_set_texture_offset", rid, &offset);
  forward("canvas_light_set_color", rid, &color);
  forward("canvas_light_set_height", rid, .5f);
  forward("canvas_light_set_energy", rid, 2.f);
  forward("canvas_light_set_z_range", rid, -1024, 512);
  forward("canvas_light_set_layer_range", rid, -2, 4);
  forward("canvas_light_set_item_cull_mask", rid, -1);
  forward("canvas_light_set_blend_mode", rid, 2);
  forward("canvas_light_set_shadow_enabled", rid, true);
  forward("canvas_item_set_light_mask", RID{703}, -1);
  hooks_attachment_close();
  rs::mirror_enable(false);
  rs::mirror_release();
  rs::resource_log().release();
  hooks_set_canvas2d(0);
  select_engine_profile(kGodot451);

  using Reason = rs2::UnsupportedReason;
  const auto count = [](const rs2::Snapshot &s, Reason reason) {
    return std::count_if(s.unsupported.begin(), s.unsupported.end(),
                         [&](const auto &r) { return r.reason == reason && !r.has_item; });
  };
  rs::Mirror m;
  m.set_canvas2d(3);
  m.set_root(10, 20, rs2::kIdentityXform);
  m.set_viewports(true);
  const auto image = image_copy();
  m.texture_2d_create(30, image, g_image, 1);
  std::uint64_t seq = 1;
  const auto snapshot = [&] { const auto current = seq++; return m.snapshot(current, current).state; };
  const auto ids = [&](std::initializer_list<std::uint32_t> expected, const char *what) {
    auto s = snapshot();
    std::sort(s.lights.begin(), s.lights.end(), [](const auto &a, const auto &b) { return a.order < b.order; });
    std::vector<std::uint32_t> actual;
    for (const auto &l : s.lights) {
      check(l.order == actual.size(), "dense order");
      actual.push_back(l.id);
    }
    check(actual == std::vector<std::uint32_t>(expected), what);
  };
  for (std::uint64_t rid : {100, 101, 102}) {
    m.canvas_light_create(rid, 1);
    m.canvas_light_set_texture(rid, 30, 1);
    m.canvas_light_attach_to_canvas(rid, 20, 1);
  }
  ids({1,2,3}, "creation order");
  const auto initial = snapshot();
  check(!initial.lights.empty(), "initial lights exist");
  if (initial.lights.empty()) return failed;
  const auto defaults = initial.lights.front();
  check(std::any_of(initial.textures.begin(), initial.textures.end(), [&](const auto &texture) {
    return texture.id == defaults.texture && texture.status == rs2::TextureStatus::Ok;
  }), "a light alone retains its texture");
  check(defaults.floats == std::array<float,15>{1,0,0,1,0,0,1,1,1,1,1,0,1,0,0} && defaults.item_mask == 1 &&
        defaults.z == std::array<std::int32_t,2>{-1024,1024} &&
        defaults.layers == std::array<std::int32_t,2>{0,0} && defaults.blend == 0,
        "engine defaults");
  m.canvas_light_attach_to_canvas(100, 0, 2);
  ids({3,2}, "erase fills gap with last");
  m.canvas_light_attach_to_canvas(100, 20, 2);
  ids({3,2,1}, "reattach appends");
  m.canvas_light_attach_to_canvas(103, 20, 2);
  check(count(snapshot(), Reason::CanvasLight) == 1, "unknown attached light");
  m.canvas_light_attach_to_canvas(104, 20, 2);
  check(count(snapshot(), Reason::CanvasLight) == 1, "unknown light reported once");
  m.canvas_light_attach_to_canvas(103, 0, 2);
  m.canvas_light_attach_to_canvas(104, 0, 2);
  m.canvas_light_attach_to_canvas(102, 20, 2);
  ids({1,2,3}, "same canvas attach erases and appends");
  m.canvas_light_set_mode(100, 0, 2);
  ids({1,2,3}, "same mode leaves order");
  m.canvas_light_set_mode(100, 1, 2);
  ids({3,2}, "directional has its own set");
  check(count(snapshot(), Reason::CanvasLightDirectional) == 1, "directional reported");
  m.canvas_light_set_mode(100, 0, 2);
  ids({3,2,1}, "changed mode appends to point set");
  m.canvas_light_set_enabled(102, false, 2);
  ids({2,1}, "disabled leaves table");
  m.canvas_light_set_enabled(102, true, 2);
  ids({3,2,1}, "enabled keeps set order");
  m.canvas_light_set_texture(102, 0, 2);
  ids({2,1}, "no texture leaves table");
  check(count(snapshot(), Reason::CanvasLightTexture) == 0, "no texture is supported");
  m.canvas_light_set_texture(102, 900, 2);
  ids({2,1}, "unknown texture leaves table");
  check(count(snapshot(), Reason::CanvasLightTexture) == 1, "unknown texture report");
  m.canvas_light_set_texture(102, 30, 2);
  m.canvas_light_set_height(102, 2.0f, 2);
  m.canvas_light_set_energy(102, .5f, 2);
  m.canvas_light_set_texture_scale(102, 2, 2);
  m.canvas_light_set_texture_offset(102, 3, 4, 2);
  m.canvas_light_set_color(102, {.2f,.3f,.4f,.5f}, 2);
  m.canvas_light_set_transform(102, {0,1,-1,0,5,6}, 2);
  m.canvas_light_set_blend_mode(102, 2, 2);
  m.canvas_light_set_item_cull_mask(102, 0xffffffff, 2);
  m.canvas_light_set_z_range(102, 7, -7, 2);
  m.canvas_light_set_layer_range(102, -2, 3, 2);
  m.canvas_light_set_shadow_enabled(102, true, 2);
  const auto changed_state = snapshot();
  const auto changed_it = std::find_if(changed_state.lights.begin(), changed_state.lights.end(),
      [](const auto &l) { return l.id == 3; });
  check(changed_it != changed_state.lights.end(), "changed light exists");
  if (changed_it == changed_state.lights.end()) return failed;
  const auto &changed = *changed_it;
  check(changed.floats == std::array<float,15>{0,1,-1,0,5,6,.2f,.3f,.4f,.5f,.5f,2,2,3,4} &&
        changed.blend == 2 && changed.item_mask == 0xffffffff &&
        changed.z == std::array<std::int32_t,2>{7,-7} &&
        changed.layers == std::array<std::int32_t,2>{-2,3}, "all setters");
  check(count(changed_state, Reason::CanvasLightShadow) == 1, "shadow reported");
  m.canvas_light_set_shadow_enabled(102, false, 2);
  m.canvas_light_set_energy(102, std::numeric_limits<float>::infinity(), 2);
  ids({2,1}, "nonfinite not listed");
  m.canvas_light_set_energy(102, .5f, 2);
  ids({3,2,1}, "finite restores id");
  m.free_rid(102, 2);
  ids({1,2}, "free fills gap");
  m.canvas_create(21, 2);
  m.canvas_create(22, 2);
  m.canvas_light_attach_to_canvas(100, 21, 2);
  m.canvas_light_attach_to_canvas(101, 22, 2);
  m.viewport_attach_canvas(10, 22, 2);
  m.viewport_attach_canvas(10, 21, 2);
  ids({2,1}, "root attachment order overrides canvas id");
  m.viewport_remove_canvas(10, 22, 2);
  m.viewport_attach_canvas(10, 22, 2);
  ids({1,2}, "root reattach appends");
  m.viewport_create(40, 2);
  m.viewport_attach_canvas(40, 22, 2);
  m.viewport_attach_canvas(40, 21, 2);
  check(count(snapshot(), Reason::CanvasLightOrder) == 1, "viewport order conflict");
  m.viewport_remove_canvas(10, 21, 2);
  m.viewport_remove_canvas(10, 22, 2);
  ids({2,1}, "other viewport first attachment order");
  m.free_rid(21, 2);
  ids({2}, "freeing canvas detaches its lights");
  m.canvas_light_attach_to_canvas(100, 999, 2);
  ids({2}, "invalid canvas attaches to none");
  m.canvas_light_attach_to_canvas(100, 20, 2);
  ids({1,2}, "canvas-free light can attach again");
  m.free_rid(40, 2);
  ids({1,2}, "unattached canvases remain in creation order");
  const auto sticky = snapshot();
  for (const auto &[reason, op] : std::array<std::pair<Reason, const char *>, 5>{
           {{Reason::CanvasLight, "canvas_light_attach_to_canvas"},
            {Reason::CanvasLightDirectional, "canvas_light_set_mode"},
            {Reason::CanvasLightShadow, "canvas_light_set_shadow_enabled"},
            {Reason::CanvasLightTexture, "canvas_light_set_texture"},
            {Reason::CanvasLightOrder, "viewport_attach_canvas"}}}) {
    check(count(sticky, reason) == 1, "reports are sticky once");
    check(std::any_of(sticky.unsupported.begin(), sticky.unsupported.end(),
                      [&](const auto &ref) {
                        return ref.reason == reason && ref.op == op && !ref.has_item;
                      }), "session report op");
  }
  m.canvas_create(23, 2);
  m.canvas_create(24, 2);
  m.canvas_light_attach_to_canvas(100, 24, 2);
  m.canvas_light_attach_to_canvas(101, 23, 2);
  ids({2,1}, "unheld canvases use creation order even when lights attach in reverse");
  m.set_viewports(false);
  m.viewport_attach_canvas(41, 24, 2);
  m.viewport_attach_canvas(41, 23, 2);
  ids({1,2}, "other viewport walks still order lights with viewport streaming off");
  m.free_rid(41, 2);
  m.canvas_light_attach_to_canvas(100, 20, 2);

  m.canvas_item_create(50, 2);
  m.set_parent(50, 20, 2);
  const auto item = snapshot().items[0];
  for (std::uint32_t mask : {0u,2u,0xffffffffu,1u}) {
    m.canvas_item_set_light_mask(50, mask, 2);
    const auto current = snapshot().items[0];
    check(current.light_mask == mask && current.content_version == item.content_version,
          "light mask is item state, not content");
  }

  // A pre-arm light participates in the engine set even though it has no wire ID.
  rs::Mirror prearm;
  prearm.set_canvas2d(3);
  prearm.set_root(10, 20, rs2::kIdentityXform);
  prearm.texture_2d_create(30, image, g_image, 1);
  prearm.texture_2d_create(31, image, g_image, 1);
  prearm.canvas_light_set_mode(99, 0, 1);
  prearm.canvas_light_set_texture(99, 31, 1);
  prearm.canvas_light_attach_to_canvas(99, 20, 1);
  prearm.canvas_light_set_shadow_enabled(99, true, 1);
  prearm.free_rid(31, 1);
  for (std::uint64_t rid : {100, 101}) {
    prearm.canvas_light_create(rid, 1);
    prearm.canvas_light_set_texture(rid, 30, 1);
    prearm.canvas_light_attach_to_canvas(rid, 20, 1);
    prearm.canvas_light_set_blend_mode(rid, 2, 1);
  }
  prearm.canvas_light_attach_to_canvas(99, 0, 2);
  const auto erased = prearm.snapshot(2, 2).state;
  check(erased.lights.size() == 2 && erased.lights[0].order == 1 &&
        erased.lights[1].order == 0, "pre-arm light erase swaps last listed light into gap");
  check(std::none_of(erased.textures.begin(), erased.textures.end(),
                     [](const auto &texture) { return texture.id == 2; }),
        "pre-arm light keeps no texture reference");
  prearm.canvas_light_set_mode(99, 1, 3);
  prearm.canvas_light_attach_to_canvas(99, 20, 3);
  prearm.canvas_light_set_mode(99, 0, 3);
  prearm.canvas_light_set_texture(99, 900, 3);
  const auto observed = prearm.snapshot(3, 3).state;
  check(observed.lights.size() == 2 && observed.unsupported.size() == 1 &&
        count(observed, Reason::CanvasLight) == 1,
        "pre-arm light is never listed and reports only canvas-light");
  prearm.free_rid(99, 4);

  // A staged image and an asynchronous delivery must appear without a second light setter.
  for (int kind : {0, 1, 2}) {
    const bool staged = kind == 1;
    const bool proxy = kind == 2;
    rs::Mirror pending;
    pending.set_canvas2d(3);
    pending.set_root(10, 20, rs2::kIdentityXform);
    pending.set_publish_pending(true);
    pending.set_viewports(true);
    const auto job = std::make_shared<rs::TextureJob>(image);
    if (staged) pending.texture_stage_pending(30);
    else pending.texture_2d_create(30, image, nullptr, 1, job);
    if (proxy) pending.texture_proxy_create(31, 30, 0, 1);
    pending.canvas_light_create(100, 1);
    pending.canvas_light_set_texture(100, proxy ? 31 : 30, 1);
    pending.canvas_light_attach_to_canvas(100, 20, 1);
    const auto waiting = pending.snapshot(1, 1).state;
    check(waiting.lights.empty() && count(waiting, Reason::CanvasLightTexture) == 0,
          staged ? "staged light texture does not report" : "delivery-pending light texture does not report");
    if (staged) pending.texture_adopt(30, image, g_image, rs2::AdoptedContent::Current, 2);
    else job->finish(image, g_image);
    const auto arrived = pending.snapshot(2, 2).state;
    check(arrived.lights.size() == 1 && count(arrived, Reason::CanvasLightTexture) == 0,
          "pending light texture appears without another setter");
  }

  rs::Mirror refused;
  refused.set_canvas2d(3);
  refused.set_root(10, 20, rs2::kIdentityXform);
  refused.texture_stage_pending(30);
  refused.canvas_light_create(100, 1);
  refused.canvas_light_set_texture(100, 30, 1);
  refused.canvas_light_attach_to_canvas(100, 20, 1);
  check(count(refused.snapshot(1, 1).state, Reason::CanvasLightTexture) == 0,
        "no sticky report before staged readback attempts delivery");
  const auto waiting_epoch = refused.epoch();
  refused.texture_stage_finished(30);
  check(refused.epoch() > waiting_epoch &&
        count(refused.snapshot(2, 2).state, Reason::CanvasLightTexture) == 1,
        "a refused staged light texture triggers publication of the report");

  // Models the two resource kinds adopted by the arm walk before the light exists.
  rs::Mirror adopted;
  adopted.set_canvas2d(3);
  adopted.set_root(10, 20, rs2::kIdentityXform);
  adopted.set_viewports(true);
  rs::Mirror::AdoptedViewport viewport;
  viewport.rid = 40;
  viewport.width = viewport.height = 96;
  viewport.default_proxy = 30;
  adopted.adopt_viewport(viewport, 1);
  adopted.texture_adopt(32, image, g_image, rs2::AdoptedContent::Current, 1);
  adopted.canvas_texture_adopt(31, 32, 0, 0, 0, 0, 1);
  adopted.canvas_light_create(100, 2);
  adopted.canvas_light_attach_to_canvas(100, 20, 2);
  adopted.canvas_light_set_texture(100, 30, 2);
  const auto viewport_light = adopted.snapshot(2, 2).state;
  check(viewport_light.lights.size() == 1 &&
        count(viewport_light, Reason::CanvasLightTexture) == 0 &&
        std::any_of(viewport_light.textures.begin(), viewport_light.textures.end(),
                    [&](const auto &t) {
                      return t.kind == rs2::TextureKind::Proxy &&
                             t.id == viewport_light.lights[0].texture;
                    }), "pre-arm viewport texture is a live proxy, with no texture report");
  adopted.canvas_light_set_texture(100, 31, 3);
  const auto canvas_light = adopted.snapshot(3, 3).state;
  check(canvas_light.lights.empty() &&
        count(canvas_light, Reason::CanvasLightTexture) == 1,
        "a pre-arm CanvasTexture cannot be sent as a light map");

  // Compare the engine's per-canvas set iteration with random attach / mode /
  // free / enable operations. The model stores the contiguous engine key arrays.
  rs::Mirror random_mirror;
  random_mirror.set_canvas2d(3);
  random_mirror.set_root(10, 20, rs2::kIdentityXform);
  random_mirror.texture_2d_create(30, image, g_image, 1);
  struct ModelLight { std::uint32_t id = 0; bool enabled = true; bool point = true; bool attached = false; bool exists = false; };
  std::array<ModelLight, 8> model{};
  std::vector<unsigned> points, directional;
  std::uint32_t next = 1;
  std::mt19937 rng(401);
  const auto remove = [&](unsigned n) {
    auto &set = model[n].point ? points : directional;
    const auto at = std::find(set.begin(), set.end(), n);
    if (at != set.end()) { *at = set.back(); set.pop_back(); }
  };
  for (unsigned step = 0; step < 1000; ++step) {
    const unsigned n = rng() % model.size();
    auto &light = model[n];
    const std::uint64_t rid = 100 + n;
    if (!light.exists) {
      const bool created = rng() % 2 == 0;
      light = {created ? next++ : 0, true, true, false, true};
      if (created) random_mirror.canvas_light_create(rid, step);
      else random_mirror.canvas_light_set_mode(rid, 0, step);
      random_mirror.canvas_light_set_texture(rid, 30, step);
    } else {
      switch (rng() % 4) {
      case 0: {
        remove(n);
        light.attached = rng() % 2;
        if (light.attached) (light.point ? points : directional).push_back(n);
        random_mirror.canvas_light_attach_to_canvas(rid, light.attached ? 20 : 0, step);
        break;
      }
      case 1: {
        remove(n);
        light.point = !light.point;
        if (light.attached) (light.point ? points : directional).push_back(n);
        random_mirror.canvas_light_set_mode(rid, light.point ? 0 : 1, step);
        break;
      }
      case 2:
        light.enabled = !light.enabled;
        random_mirror.canvas_light_set_enabled(rid, light.enabled, step);
        break;
      case 3:
        remove(n);
        light.exists = false;
        random_mirror.free_rid(rid, step);
        break;
      }
    }
    std::vector<std::uint32_t> expected, actual;
    for (unsigned k : points) if (model[k].enabled && model[k].id != 0) expected.push_back(model[k].id);
    auto state = random_mirror.snapshot(step + 1, step + 1).state;
    std::sort(state.lights.begin(), state.lights.end(), [](const auto &a, const auto &b) { return a.order < b.order; });
    for (const auto &l : state.lights) actual.push_back(l.id);
    check(actual == expected, "random engine set order");
  }

  rs::Mirror timing;
  timing.set_canvas2d(3);
  timing.set_root(10, 20, rs2::kIdentityXform);
  timing.canvas_light_attach_to_canvas(99, 999, 1);
  timing.canvas_light_create(100, 1);
  timing.canvas_light_set_enabled(100, false, 1);
  timing.canvas_light_set_mode(100, 1, 1);
  timing.canvas_light_set_shadow_enabled(100, true, 1);
  timing.canvas_light_attach_to_canvas(100, 20, 1);
  timing.canvas_light_set_texture(100, 900, 1);
  check(timing.snapshot(1, 1).state.unsupported.empty(), "disabled and invalid attachments do not report");
  timing.canvas_light_set_enabled(100, true, 2);
  check(count(timing.snapshot(2, 2).state, Reason::CanvasLightDirectional) == 1,
        "directional report appears when enabled and attached");
  timing.canvas_light_set_mode(100, 0, 3);
  const auto unavailable = timing.snapshot(3, 3).state;
  check(count(unavailable, Reason::CanvasLightTexture) == 1 &&
        count(unavailable, Reason::CanvasLightShadow) == 0, "unavailable point texture report");

  rs::Mirror legacy;
  legacy.set_canvas2d(2);
  legacy.set_root(10,20,rs2::kIdentityXform);
  legacy.canvas_light_create(100,1);
  legacy.canvas_light_set_mode(100,1,1);
  legacy.canvas_light_set_shadow_enabled(100,true,1);
  legacy.canvas_light_set_texture(100,900,1);
  legacy.canvas_light_attach_to_canvas(100,20,1);
  const auto v2 = legacy.snapshot(1,1).state;
  check(v2.lights.empty() && v2.unsupported.size() == 1 &&
        count(v2,Reason::CanvasLight) == 1, "version 2 keeps old attach report");
  return failed;
}

}  // namespace

int main(int argc, char **argv) {
  const std::string mode = argc > 1 ? argv[1] : "";
  const bool wide_digest = mode == "digest-wide";
  fake::install();
  hooks_set_main_thread();
  if (mode.empty() && (test_skeletons() || test_lights() || test_surfaces_411())) return 1;
  Server server;
  if (!server.arm()) {
    std::fprintf(stderr, "FAIL the fake server's table arms\n");
    return 1;
  }
  hooks_attachment_open();
  int failures = 0;
  if (mode == "bench") {
    run_bench(server);
  } else if (mode == "threads") {
    failures = run_threads(server) ? 0 : 1;
    std::printf("rs_hook_stream_test threads: %d failures\n", failures);
  } else {
    if (mode.empty()) failures += test_replace_first(server);
    if (mode.empty()) failures += test_converted_meshes(server);
    if (mode.empty()) failures += test_lone_skin_bit(server);
    const std::uint32_t seeds = argc > 2 ? static_cast<std::uint32_t>(std::atoi(argv[2])) : 12;
    std::string all;
    for (std::uint32_t seed = 1; seed <= seeds; ++seed) {
      const Outcome plain = run_random(server, seed, false, wide_digest);
      all += plain.digest;
      if (!plain.failure.empty()) {
        ++failures;
        std::fprintf(stderr, "FAIL seed %u: %s\n", seed, plain.failure.c_str());
      }
      if (mode == "digest" || wide_digest) continue;
      const Outcome checked = run_random(server, seed, true);
      if (!checked.failure.empty() || checked.digest != plain.digest) {
        ++failures;
        std::fprintf(stderr, "FAIL seed %u with the full walk: %s\n", seed,
                     checked.failure.empty() ? "the transactions differ" : checked.failure.c_str());
      }
    }
    Outcome seen;
    for (std::uint32_t seed = 1; mode.empty() && seed <= 2 * seeds; ++seed) {
      const Outcome checked = run_random(server, seed, true, true);
      if (!checked.failure.empty()) {
        ++failures;
        std::fprintf(stderr, "FAIL wide seed %u: %s\n", seed, checked.failure.c_str());
      }
      seen.materials += checked.materials;
      seen.multimeshes += checked.multimeshes;
      seen.emitters += checked.emitters;
      seen.textures += checked.textures;
      seen.variants += checked.variants;
    }
    if (mode.empty() && (seen.materials == 0 || seen.multimeshes == 0 || seen.emitters == 0 ||
                         seen.textures == 0 || seen.variants == 0)) {
      ++failures;
      std::fprintf(stderr, "FAIL the wide edits miss a kind of entry\n");
    }
    std::printf("rs_hook_stream_test: %u seeds, %d failures, digest %s\n", seeds, failures,
                sha256_hex(reinterpret_cast<const std::uint8_t *>(all.data()), all.size()).c_str());
  }
  rs::mirror_enable(false);
  hooks_attachment_close();
  return failures ? 1 : 0;
}
