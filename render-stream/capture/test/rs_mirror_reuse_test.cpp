// What the mirror keeps between snapshots to do less work: the storage it recycles stays inside its
// byte budget and out of every snapshot, and what it does not derive again is what the full walk
// derives.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <malloc.h>
#include <memory>
#include <new>
#include <string>
#include <type_traits>
#include <vector>

#include "rs_captured.h"
#include "rs_mesh_payload.h"
#include "rs_mirror.h"
#include "rs_sha256.h"

namespace {
std::size_t g_live = 0;    // bytes allocated now (this test has one thread)
std::size_t g_blocks = 0;  // allocations of at least kBlock bytes so far
constexpr std::size_t kBlock = 1024;

void *count_in(void *p, std::size_t n) {
  if (p == nullptr) throw std::bad_alloc();
  g_live += malloc_usable_size(p);
  g_blocks += n >= kBlock;
  return p;
}
void count_out(void *p) {
  g_live -= malloc_usable_size(p);
  std::free(p);
}
}  // namespace

[[gnu::noinline]] void *operator new(std::size_t n) { return count_in(std::malloc(n), n); }
[[gnu::noinline]] void operator delete(void *p) noexcept { if (p != nullptr) count_out(p); }
[[gnu::noinline]] void operator delete(void *p, std::size_t) noexcept { if (p != nullptr) count_out(p); }

namespace {
using namespace grc::rs2;
using grc::rs::Captured;
using grc::rs::Mirror;

int g_failures = 0;
void check(bool ok, const char *what) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL %s\n", what);
  }
}

constexpr std::uint64_t kCanvas = 2;
constexpr std::size_t kBudget = 512u << 10;

void start(Mirror *m) { m->set_root(1, kCanvas, kIdentityXform); }

void record_rects(Mirror *m, std::uint64_t item, std::size_t n, float x, std::uint64_t frame) {
  m->clear(item, frame);
  for (std::size_t i = 0; i < n; ++i) {
    m->add_rect(item, {x, static_cast<float>(i), 1, 1}, kWhite, false, frame);
  }
}

void record_polyline(Mirror *m, std::uint64_t item, std::size_t points, float x, std::uint64_t frame) {
  m->clear(item, frame);
  m->add_polyline(item, std::vector<Point2>(points, Point2{x, 1}), {kWhite}, 1.0f, false, false, frame);
}

// Lists published full, then recorded short twice over: the full ones and the short ones in their
// storage all pass through the pool while snapshots hold them. `record(m, item, full, x, frame)`.
template <typename Record>
void check_retirement(const char *what, std::uint64_t items, Record record) {
  Mirror m;
  start(&m);
  std::deque<Captured> held;
  for (std::uint64_t i = 0; i < items; ++i) {
    m.canvas_item_create(100 + i, 0);
    m.set_parent(100 + i, kCanvas, 0);
    record(&m, 100 + i, false, 0.0f, 0);
  }
  std::uint64_t frame = 1;
  held.push_back(m.snapshot(frame, frame));
  held.clear();
  m.snapshot(frame, frame);
  const std::size_t before = g_live;
  bool bounded = true;
  for (const bool full : {true, false, false, false}) {
    ++frame;
    for (std::uint64_t i = 0; i < items; ++i) {
      record(&m, 100 + i, full, static_cast<float>(frame), frame);
    }
    held.push_back(m.snapshot(frame, frame));
    bounded = bounded && m.retained_storage_bytes() <= kBudget;
  }
  held.clear();
  // Every item is back to one short list of its own, as before the full ones.
  const std::size_t grown = g_live > before ? g_live - before : 0;
  std::printf("%s: %zu bytes more than before, %zu counted as retained\n", what, grown,
              m.retained_storage_bytes());
  check(bounded && m.retained_storage_bytes() <= kBudget, what);
  check(grown <= kBudget + (16u << 10), what);
}

void test_retained_bytes() {
  // The block sizes of mimalloc, which the Windows library uses, and of glibc.
  check(grc::rs::heap_block_bytes(32776) == 40960 && grc::rs::heap_block_bytes(8) == 32 &&
            grc::rs::heap_block_bytes(24) == 32 && grc::rs::heap_block_bytes(0) == 0,
        "a block is weighed as the heap rounds it");
  check_retirement("long lists replaced by short ones", 1024,
                   [](Mirror *m, std::uint64_t item, bool full, float x, std::uint64_t frame) {
                     record_rects(m, item, full ? 256 : 1, x, frame);
                   });
  check_retirement("lists of the longest kind", 64,
                   [](Mirror *m, std::uint64_t item, bool full, float x, std::uint64_t frame) {
                     record_rects(m, item, full ? 1024 : 1, x, frame);
                   });
  check_retirement("short lists with large geometry", 256,
                   [](Mirror *m, std::uint64_t item, bool full, float x, std::uint64_t frame) {
                     record_polyline(m, item, full ? 20000 : 2, x, frame);
                   });
  // Each of these commands holds three allocations of a few bytes: the heap's own share counts.
  check_retirement("commands with tiny geometry", 4,
                   [](Mirror *m, std::uint64_t item, bool full, float x, std::uint64_t frame) {
                     static constexpr std::size_t kCounts[] = {512, 512, 256, 32};
                     m->clear(item, frame);
                     for (std::size_t i = 0; i < (full ? kCounts[item % 4] : 1); ++i) {
                       m->add_primitive(item, {Point2{x, 1}}, {kWhite}, {Point2{0, 0}}, 0, false, frame);
                     }
                   });
  check_retirement("many different small lists", 2000,
                   [](Mirror *m, std::uint64_t item, bool full, float x, std::uint64_t frame) {
                     record_rects(m, item, full ? 1 + item % 7 : 1, x, frame);
                   });
}

// Identical re-records keep one unpublished list each. They share the budget.
void test_identical_rerecords_share_the_budget() {
  Mirror m;
  start(&m);
  for (std::uint64_t i = 0; i < 1000; ++i) m.canvas_item_create(100 + i, 0);
  for (std::uint64_t frame = 1; frame <= 3; ++frame) {
    for (std::uint64_t i = 0; i < 1000; ++i) record_rects(&m, 100 + i, 16, 1.0f, frame);
    m.snapshot(frame, frame);
    check(m.retained_storage_bytes() <= kBudget, "identical re-records stay inside the budget");
  }
}

// The point of keeping storage: a steady redraw allocates no list, equal or not.
void test_steady_rerecords_allocate_no_list() {
  Mirror m;
  start(&m);
  for (std::uint64_t i = 0; i < 20; ++i) {
    m.canvas_item_create(100 + i, 0);
    m.set_parent(100 + i, kCanvas, 0);
  }
  std::deque<Captured> held;
  std::size_t blocks = 0;
  for (std::uint64_t frame = 1; frame <= 30; ++frame) {
    const std::size_t before = g_blocks;
    for (std::uint64_t i = 0; i < 20; ++i) {
      record_rects(&m, 100 + i, 8, i < 10 ? 1.0f : static_cast<float>(frame), frame);
    }
    if (frame > 10) blocks += g_blocks - before;
    held.push_back(m.snapshot(frame, frame));
    if (held.size() > 2) held.pop_front();
  }
  check(blocks == 0, "a steady re-record takes the storage of an earlier list");
}

// Recycled lists are written in place, so they must not be const objects.
static_assert(!std::is_const_v<SharedVector<Command>::Storage>);

void test_snapshots_keep_their_lists() {
  Mirror m;
  start(&m);
  for (std::uint64_t i = 0; i < 8; ++i) m.canvas_item_create(100 + i, 0);
  std::deque<Captured> held;
  bool same = true;
  for (std::uint64_t frame = 1; frame <= 40; ++frame) {
    for (std::uint64_t i = 0; i < 8; ++i) record_rects(&m, 100 + i, 4, static_cast<float>(frame), frame);
    held.push_back(m.snapshot(frame, frame));
    if (held.size() > 1 + frame % 5) held.pop_front();
    for (const Captured &c : held) {
      for (const ItemState &item : c.state.items) {
        same = same && item.commands.size() == 4 &&
               item.commands[3].rect[0] == static_cast<float>(c.state.frame);
      }
    }
  }
  check(same, "a snapshot's lists are never the storage of a later record");
}

grc::rs::MeshSurfaceInput triangle() {
  grc::rs::MeshSurfaceInput s;
  s.copy.status = "ok";
  s.copy.primitive = 3;
  s.copy.format = 1u | (1ull << 25);
  s.copy.vertex_count = 3;
  auto payload = std::make_shared<grc::rs::PayloadBytes>(std::size_t{4096}, std::uint8_t{1});
  // The header's magic and an empty meta block; the rest is the body.
  for (std::size_t i = 8; i < 12; ++i) (*payload)[i] = 0;
  s.copy.hash = grc::sha256_hex(payload->data(), payload->size());
  s.bytes = payload;
  return s;
}

void test_mesh_region_in_place() {
  Mirror m;
  start(&m);
  Mirror::V11Options options;
  options.mesh_dynamic.mode = MeshDynamicMode::All;
  m.set_v11(options);
  m.set_dynamic_hash_readers(false);
  m.mesh_create(50, 1);
  m.mesh_add_surface(50, triangle(), 1);
  Captured last = m.snapshot(1, 1);
  const auto write = [&m](std::uint8_t value, std::uint64_t frame) {
    const std::vector<std::uint8_t> bytes(8, value);
    grc::rs::MeshRegionWrite w;
    w.offset = 100;
    w.data = bytes.data();
    w.size = bytes.size();
    m.mesh_surface_update_region(50, "mesh_surface_update_vertex_region", 0, true, &w, frame);
  };
  std::uint64_t frame = 2;
  bool right = true;
  for (; frame <= 10; ++frame) {
    const Captured before = std::move(last);
    const auto held = before.state.meshes[0].surfaces[0].body;
    const std::uint8_t old = (*held)[100 - 12];
    write(static_cast<std::uint8_t>(frame), frame);
    last = m.snapshot(frame, frame);
    const auto now = last.state.meshes[0].surfaces[0].body;
    right = right && (*held)[100 - 12] == old && (*now)[100 - 12] == frame && (*now)[99 - 12] == 1 &&
            (*now)[108 - 12] == 1;
  }
  check(right, "each snapshot has the bytes of its own frame");
  check(m.stats().mesh_payload_copies == 1,
        "a keyed surface is copied from the hook once and written in place from then on");

  // With a hash reader the snapshot names the payload: a write copies it while it is held, and not
  // after the snapshot is gone.
  m.set_dynamic_hash_readers(true);
  last = Captured();
  Captured hashed = m.snapshot(frame, frame);
  const auto payload = hashed.payloads.begin()->second;
  const std::uint8_t old = (*payload)[100];
  const auto copies = m.stats().mesh_payload_copies;
  write(99, ++frame);
  check((*payload)[100] == old && m.stats().mesh_payload_copies == copies + 1,
        "a held payload is copied before it is written");
  write(98, ++frame);
  check(m.stats().mesh_payload_copies == copies + 1, "the copy is the mirror's own");
}

// An unpublished item moves under its own id when it enters a subtree that is held back together with
// a published one. It is held back all the same.
void test_unpublished_item_under_an_unknown_parent() {
  Mirror m;
  start(&m);
  m.set_unknown_item_policy(UnknownItemPolicy::Skip);
  m.set_hc_shadow(true);
  m.canvas_item_create(100, 0);
  m.set_parent(100, kCanvas, 0);
  m.snapshot(1, 1);
  m.canvas_item_create(101, 2);
  m.set_parent(100, 101, 2);
  m.set_parent(101, 999, 2);  // nothing has this RID
  const Captured held = m.snapshot(2, 2);
  check(held.state.items.size() == 0 && m.hc_shadow_failure().empty(),
        "both items are left out while their root's parent is unknown");
}

}  // namespace

int main() {
  test_retained_bytes();
  test_identical_rerecords_share_the_budget();
  test_steady_rerecords_allocate_no_list();
  test_snapshots_keep_their_lists();
  test_mesh_region_in_place();
  test_unpublished_item_under_an_unknown_parent();
  std::printf("rs_mirror_reuse_test: %d failures\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}
