// Drives the armed hook thunks through a fake server's shadow table, with adoption active, and
// snapshots every frame.
//   (no argument)  randomized edits; every snapshot is compared with the mirror's full walk
//   digest [seeds] the same edits, printing one SHA-256 over every encoded transaction and payload
//   threads        hooks on worker threads while the main thread snapshots (for a race detector)
//   bench          times each hook and the snapshot of a scene shaped like a busy 2D game
// The digest of two builds of the capture must agree.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "abi.h"
#include "calib.h"
#include "fake_godot_iface.h"
#include "hooks.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_adopt.h"
#include "rs_captured.h"
#include "rs_mesh_payload.h"
#include "rs_mirror.h"
#include "rs_resource_log.h"
#include "rs_sha256.h"
#include "rs_texture_payload.h"
#include "vtable.h"

namespace {
using namespace grc;
using Clock = std::chrono::steady_clock;

enum Slot : std::size_t {
  kItemCreate, kItemClear, kItemParent, kItemTransform, kItemModulate, kItemDrawIndex, kItemVisible,
  kItemMaterial, kItemUseParentMaterial, kAddTransform, kAddGlyph, kAddTexture, kAddMeshSlot,
  kAddRectSlot, kMeshCreateSlot, kMeshSurface, kMeshVertex, kMeshAttribute, kFreeSlot,
  kMaterialCreateSlot, kSlots
};
const char *const kNames[kSlots] = {
    "canvas_item_create", "canvas_item_clear", "canvas_item_set_parent", "canvas_item_set_transform",
    "canvas_item_set_modulate", "canvas_item_set_draw_index", "canvas_item_set_visible",
    "canvas_item_set_material", "canvas_item_set_use_parent_material",
    "canvas_item_add_set_transform", "canvas_item_add_msdf_texture_rect_region",
    "canvas_item_add_texture_rect", "canvas_item_add_mesh", "canvas_item_add_rect", "mesh_create",
    "mesh_add_surface", "mesh_surface_update_vertex_region", "mesh_surface_update_attribute_region",
    "free", "material_create"};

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

void start_stream() {
  rs::mirror_enable(false);
  rs::mirror_release();
  rs::resource_log().release();
  hooks_release_arm();  // the hooks' own mesh buffers: RIDs restart with every run
  auto &m = rs::mirror_instance();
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

struct Outcome {
  std::string digest, failure, references;
  std::uint64_t dirty_visits = 0;
};

Outcome run_random(Server &s, std::uint32_t seed, bool shadow) {
  std::mt19937 random(seed);
  const auto pick = [&random](std::uint32_t n) { return static_cast<std::uint32_t>(random() % n); };
  g_next_rid = 1000;
  start_stream();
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
  }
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
}  // namespace

int main(int argc, char **argv) {
  const std::string mode = argc > 1 ? argv[1] : "";
  fake::install();
  hooks_set_main_thread();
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
    const std::uint32_t seeds = argc > 2 ? static_cast<std::uint32_t>(std::atoi(argv[2])) : 12;
    std::string all;
    for (std::uint32_t seed = 1; seed <= seeds; ++seed) {
      const Outcome plain = run_random(server, seed, false);
      all += plain.digest;
      if (!plain.failure.empty()) {
        ++failures;
        std::fprintf(stderr, "FAIL seed %u: %s\n", seed, plain.failure.c_str());
      }
      if (mode == "digest") continue;
      const Outcome checked = run_random(server, seed, true);
      if (!checked.failure.empty() || checked.digest != plain.digest) {
        ++failures;
        std::fprintf(stderr, "FAIL seed %u with the full walk: %s\n", seed,
                     checked.failure.empty() ? "the transactions differ" : checked.failure.c_str());
      }
    }
    std::printf("rs_hook_stream_test: %u seeds, %d failures, digest %s\n", seeds, failures,
                sha256_hex(reinterpret_cast<const std::uint8_t *>(all.data()), all.size()).c_str());
  }
  rs::mirror_enable(false);
  hooks_attachment_close();
  return failures ? 1 : 0;
}
