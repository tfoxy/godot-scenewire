// Unit test for the retained canvas mirror (src/rs_mirror.h).
//
// Drives the mirror through its public API exactly as the hooks do, with plain
// uint64 RIDs and no engine, and checks the snapshots against
// render-stream.md "Transaction record" and "Unsupported operations"
// and render-stream.md "Textures and variants"; also omit-op, the mutation
// epoch, canvas_item_clear resetting clip, the msdf tap and perturb-glyph, and
// the render-stream/4 immediate geometry taps, add_set_transform, add_clip_ignore (a typed
// refusal), the RID() ambiguity and perturb-vertex, the mesh
// table: ids, versions, whole-surface payloads, tombstones, add_mesh, unsupported/unknown meshes,
// omit-op and perturb-vertex on payloads, and : the opt-in Skip
// policy's exclusion rules (unknown target, unknown parent, reparent into/out of a withheld
// subtree with re-keying, free of an unknown RID) and patch/full equivalence over them.

#include <cmath>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <limits>
#include <optional>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "engine_profile.h"
#include "rs13_predict.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_flipbooks.h"
#include "rs_static_textures.h"
#include "rs_command_digest.h"
#include "rs_mesh_payload.h"
#include "rs_registry.h"
#include "rs_mirror.h"
#include "rs_records.h"
#include "rs_sha256.h"
#include "rs_shader_payload.h"
#include "rs_texture_release.h"
#include "rs_texture_worker.h"
#include "rs_texture_payload.h"

namespace {

using grc::rs2::Color4;
using grc::rs2::CommandKind;
using grc::rs2::FailureReason;
using grc::rs::Mirror;
using grc::rs2::ParentKind;
using grc::rs2::Rect4;
using grc::rs2::Snapshot;
using grc::rs2::UnsupportedReason;
using grc::rs2::Xform;

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const std::string &what) {
  ++g_checks;
  if (!condition) {
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
    ++g_failures;
  }
}

constexpr uint64_t kRootViewport = 0x1000;
constexpr uint64_t kRootCanvas = 0x2000;
constexpr Xform kRootXform = {1, 0, 0, 1, 0, 0};
constexpr Color4 kRed = {1, 0, 0, 1};
constexpr Color4 kGreen = {0, 1, 0, 1};
constexpr Rect4 kRect = {0, 0, 96, 64};

// A mirror with the root bound, as after a successful arm-time root query.
void bind_root(Mirror *mirror) {
  mirror->reset();
  mirror->set_root(kRootViewport, kRootCanvas, kRootXform);
}

const grc::rs2::ItemState *item(const Snapshot &s, uint32_t id) {
  for (const auto &it : s.items) {
    if (it.id == id) return &it;
  }
  return nullptr;
}

const grc::rs2::CanvasState *canvas(const Snapshot &s, uint32_t id) {
  for (const auto &c : s.canvases) {
    if (c.id == id) return &c;
  }
  return nullptr;
}

bool has_failure(const Snapshot &s, FailureReason reason) {
  for (const auto &f : s.failures) {
    if (f.reason == reason) return true;
  }
  return false;
}

std::vector<uint32_t> ids(const std::vector<uint32_t> &list) { return list; }

// The item-level entries of a snapshot, as (item, op, reason) in order.
struct Entry {
  uint32_t item;
  std::string op;
  UnsupportedReason reason;
  bool operator==(const Entry &o) const {
    return item == o.item && op == o.op && reason == o.reason;
  }
};

std::vector<Entry> item_entries(const Snapshot &s) {
  std::vector<Entry> out;
  for (const auto &u : s.unsupported) {
    if (u.has_item) out.push_back({u.item, u.op, u.reason});
  }
  return out;
}

std::vector<Entry> ties(const Snapshot &s) {
  std::vector<Entry> out;
  for (const auto &u : s.unsupported) {
    if (u.reason == UnsupportedReason::DrawIndexTie) out.push_back({u.item, u.op, u.reason});
  }
  return out;
}

Entry tie(uint32_t id) { return {id, "canvas_item_set_draw_index", UnsupportedReason::DrawIndexTie}; }

// G55d (render-stream.md "Unsupported operations"): a material RID the material table does
// not know is item-level unknown-material (never /4's unsupported-state).
bool has_material_entry(const Snapshot &s, uint32_t id) {
  for (const auto &u : s.unsupported) {
    if (u.has_item && u.item == id && u.reason == UnsupportedReason::UnknownMaterial &&
        u.op == "canvas_item_set_material")
      return true;
  }
  return false;
}

// Calibrator 7: canvas_item_attach_skeleton with a non-null skeleton, the
// same unsupported-state idea as a non-null material, under its own op name.
bool has_skeleton_entry(const Snapshot &s, uint32_t id) {
  for (const auto &u : s.unsupported) {
    if (u.has_item && u.item == id && u.reason == UnsupportedReason::UnsupportedState &&
        u.op == "canvas_item_attach_skeleton")
      return true;
  }
  return false;
}

// canvas2d (render-stream.md "Canvas 2D"): the root view, from the root query and the three
// setters, the clear colour, and the snap-2d entry that follows the view.
void test_canvas2d_root_view() {
  using grc::rs2::RootView;
  using grc::rs2::Transaction;
  using grc::rs2::make_patch;
  const Color4 clear = {0.25f, 0.5f, 0.75f, 1.0f};
  const auto same = [](const std::optional<RootView> &v, uint32_t mask, bool transforms,
                       bool vertices, const Color4 &color) {
    return v && v->canvas_cull_mask == mask && v->snap_2d_transforms == transforms &&
           v->snap_2d_vertices == vertices && v->clear_color == color;
  };
  const auto snap_op = [](const Snapshot &s) {
    std::string op;
    for (const auto &entry : s.unsupported) {
      if (entry.reason == UnsupportedReason::Snap2d) op += entry.op;
    }
    return op;
  };
  const auto only_root = [](const Transaction &t) {
    return t.items.empty() && t.canvases.empty() && t.textures.empty() && t.meshes.empty() &&
           t.shaders.empty() && t.materials.empty() && t.removed_items.empty() &&
           t.removed_canvases.empty() && t.removed_textures.empty();
  };

  Mirror m;
  m.set_canvas2d(true);
  // Seen before arming: the records survive the arm's reset. Another viewport's do not count.
  m.note_viewport_snap_vertices(kRootViewport, true);
  m.note_viewport_cull_mask(kRootViewport + 1, 1);
  bind_root(&m);
  m.set_root_view_start(3, false, false);
  check(m.set_root_clear_color(clear), "a finite clear colour");
  const Snapshot a = m.snapshot(1, 1).state;
  check(same(a.root_view, 3, false, true, clear),
        "the root query's values, but a setter call on the root that came earlier wins");
  check(snap_op(a) == "viewport_set_snap_2d_vertices_to_pixel", "snap-2d follows the root view");

  const std::uint64_t epoch = m.epoch();
  m.note_viewport_snap_vertices(kRootViewport, true);
  m.note_viewport_cull_mask(kRootViewport + 1, 9);
  check(m.set_root_clear_color(clear) && m.epoch() == epoch, "no change moves no epoch");
  const Snapshot b = m.snapshot(2, 2).state;
  const Transaction still = make_patch(a, b);
  check(only_root(still) && still.unsupported_as_base && same(still.root_view, 3, false, true, clear),
        "no change: a patch with the complete root view and nothing else");

  // Each value alone, as a patch against the snapshot before it.
  Snapshot base = b;
  const auto patched = [&](const std::string &label, uint32_t mask, bool transforms, bool vertices,
                           const Color4 &color, const std::string &op) {
    const Snapshot next = m.snapshot(base.seq + 1, base.frame + 1).state;
    const Transaction t = make_patch(base, next);
    check(only_root(t) && same(t.root_view, mask, transforms, vertices, color), label + " alone");
    check(snap_op(next) == op && t.unsupported_as_base == (snap_op(base) == op),
          label + ": the unsupported list fits the flags");
    base = next;
  };
  std::uint64_t before = m.epoch();
  m.note_viewport_snap_vertices(kRootViewport, false);
  check(m.epoch() != before, "a changed root flag moves the epoch");
  patched("snap vertices off", 3, false, false, clear, "");
  m.note_viewport_snap_transforms(kRootViewport, true);
  patched("snap transforms on", 3, true, false, clear,
          "viewport_set_snap_2d_transforms_to_pixel");
  m.note_viewport_cull_mask(kRootViewport, 5);
  patched("cull mask", 5, true, false, clear, "viewport_set_snap_2d_transforms_to_pixel");
  before = m.epoch();
  const Color4 other = {0.0f, 0.5f, 0.75f, 1.0f};
  check(m.set_root_clear_color(other) && m.epoch() != before, "a new clear colour moves the epoch");
  patched("clear colour", 5, true, false, other, "viewport_set_snap_2d_transforms_to_pixel");

  const float nan = std::numeric_limits<float>::quiet_NaN();
  const float inf = std::numeric_limits<float>::infinity();
  check(!m.set_root_clear_color({nan, 0.5f, -inf, 1.0f}), "not finite is reported");
  check(same(m.snapshot(20, 20).state.root_view, 5, true, false, {0.0f, 0.5f, 0.0f, 1.0f}),
        "a component that is not finite is carried as 0");

  // A freed viewport's records go, by the streaming free and by the standby and lean one.
  for (const bool streaming : {true, false}) {
    Mirror freed;
    freed.set_canvas2d(true);
    freed.note_viewport_cull_mask(kRootViewport, 5);
    if (streaming) {
      freed.free_rid(kRootViewport, 1);
    } else {
      freed.forget_freed_rid(kRootViewport);
    }
    bind_root(&freed);
    freed.set_root_view_start(3, false, false);
    check(freed.root_view().canvas_cull_mask == 3,
          std::string("a freed viewport keeps no record, ") + (streaming ? "streaming" : "standby"));
  }

  // Without the switch there is no root view, and the session's flags decide.
  Mirror off;
  off.note_viewport_snap_vertices(kRootViewport, true);
  bind_root(&off);
  off.set_snap_2d(false, false);
  const Snapshot plain = off.snapshot(1, 1).state;
  check(!plain.root_view && snap_op(plain).empty(), "no root view without canvas2d");
}

void test_fresh_session() {
  Mirror m;
  bind_root(&m);
  const Snapshot s = m.snapshot(7, 9).state;
  check(s.seq == 7 && s.frame == 9, "seq and frame are copied");
  check(s.failures.empty(), "a bound root has no failure");
  check(s.status() == grc::rs2::TransactionStatus::Ok, "status ok");
  check(s.canvases.size() == 1, "only the root canvas");
  const auto *root = canvas(s, 1);
  check(root != nullptr && root->origin == grc::rs2::Origin::RootQuery &&
            root->role == grc::rs2::CanvasRole::Root && root->attached && root->items.empty(),
        "canvas 1 is the root: root-query, role root, attached, no items");
  check(s.items.empty() && s.unsupported.empty(), "no items, no unsupported");
}

void test_ids_and_recycled_rid() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.canvas_item_create(101, 1);
  m.canvas_create(200, 1);
  Snapshot s = m.snapshot(1, 1).state;
  check(item(s, 1) != nullptr && item(s, 2) != nullptr, "items get ids 1, 2");
  check(canvas(s, 2) != nullptr && canvas(s, 2)->origin == grc::rs2::Origin::Created &&
            canvas(s, 2)->role == grc::rs2::CanvasRole::None && !canvas(s, 2)->attached,
        "a created canvas gets id 2 (after the root), role none, not attached");
  check(item(s, 1)->visibility_layer == 0xFFFFFFFFu && item(s, 1)->visible &&
            item(s, 1)->modulate == grc::rs2::kWhite &&
            item(s, 1)->content_version == grc::rs::command_list_digest({}) &&
            item(s, 1)->parent.kind == ParentKind::None,
        "a new item has the RenderingServer defaults");

  // Free item 1, then let the engine hand the same RID value out again: it is
  // a new object and must get a new id, never 1 again.
  m.free_rid(100, 2);
  m.canvas_item_create(100, 2);
  s = m.snapshot(2, 2).state;
  check(item(s, 1) == nullptr, "freed item 1 is gone");
  check(item(s, 3) != nullptr, "the recycled RID gets id 3");
  check(s.items.size() == 2 && s.items[0].id == 2 && s.items[1].id == 3, "items sorted by id");

  m.free_rid(200, 3);
  m.canvas_create(200, 3);
  s = m.snapshot(3, 3).state;
  check(canvas(s, 2) == nullptr && canvas(s, 3) != nullptr, "a recycled canvas RID gets id 3");
  check(s.failures.empty(), "no failure from any of that");
}

void test_flipbook_idle_redraw() {
  namespace books = grc::rs::flipbooks;
  for (int scenario = 0; scenario < 6; ++scenario) {
    const bool ungranted_snapshot = scenario == 1;
    const bool later_change = scenario == 2;
    const bool leave = scenario == 3;
    const bool redraw_after_binding = scenario == 4;
    const bool first_draw_after_binding = scenario == 5;
    Mirror m;
    bind_root(&m);
    m.canvas_item_create(100, 1);
    m.set_parent(100, kRootCanvas, 1);
    m.texture_2d_placeholder_create(200, 1);
    if (!first_draw_after_binding) m.add_texture_rect(100, kRect, 200, false, kRed, false, 1);
    if (ungranted_snapshot) m.snapshot(1, 1);

    books::Host host;
    int frame_texture = 0;
    const books::Request request{1, 100, {}, 12, true, {{&frame_texture}}};
    const auto target = [&](std::uint64_t rid, books::Target &out) -> std::string {
      return m.flipbook_target(rid, &out) && out.item ? "" : "invalid-target";
    };
    const auto alive = [](const books::Source &) { return true; };
    if (leave) host.grant(2);
    host.begin(request, 1000, target, [](const books::FrameRequest &, books::Source &out) -> std::string {
      out = {200, {0, 0, 16, 16}, 16, 16, 200};
      return {};
    }, alive);
    if (leave) host.leave(2);
    if (!redraw_after_binding && !first_draw_after_binding) {
      m.clear(100, 1);
      m.add_texture_rect(100, kRect, 200, false, ungranted_snapshot || leave ? kGreen : kRed, false, 1);
    }
    host.bind_pending(1001, target);
    check(!host.needs_binding(), "the idle host binds a begin just once");
    if (ungranted_snapshot) m.snapshot(2, 1);
    if (later_change || redraw_after_binding || first_draw_after_binding) {
      m.clear(100, 2);
      m.add_texture_rect(100, kRect, 200, false, later_change ? kGreen : kRed, false, 2);
    }
    host.grant(1);
    const auto capture = m.snapshot(3, 3);
    const auto book_frame = host.sample(capture, 3000,
        [&](std::uint64_t rid) { return m.flipbook_texture_id(rid); },
        [](const books::Source &) { return books::ImageRead{}; }, alive);
    const auto events = book_frame ? host.take(1, *book_frame, true) : std::vector<books::Event>{};
    check(book_frame && events.size() == (later_change ? 0u : 1u),
          later_change ? "a later idle redraw with changed commands retires the retained book"
                       : "an idle begin survives identical redraw or a change in its own frame");
    if (first_draw_after_binding) {
      check(events.size() == 1 && events[0].frames[0].destination == kRect,
            "a begin before the first draw takes its destination when that draw is captured");
    }
  }
}

void test_flipbook_source_lifetime() {
  namespace books = grc::rs::flipbooks;
  Mirror m;
  bind_root(&m);
  m.texture_2d_placeholder_create(200, 1);
  const auto create = [&](std::uint64_t rid) {
    m.canvas_item_create(rid, 1);
    m.set_parent(rid, kRootCanvas, 1);
    m.add_texture_rect(rid, kRect, 200, false, kRed, false, 1);
  };
  const auto resolve_target = [&](std::uint64_t rid, books::Target &out) -> std::string {
    return m.flipbook_target(rid, &out) && out.item ? "" : "invalid-target";
  };
  const auto resolve_source = [](const books::FrameRequest &, books::Source &out) -> std::string {
    out = {201, {0, 0, 16, 16}, 16, 16, 201};
    return {};
  };
  bool source_exists = true;
  const auto alive = [&](const books::Source &) { return source_exists; };
  const auto fixed_texture = [&](std::uint64_t rid) { return m.flipbook_texture_id(rid); };
  int reads = 0;
  const auto read = [&](const books::Source &) {
    ++reads;
    return books::ImageRead{};
  };
  create(100);
  for (bool granted : {false, true}) {
    books::Host host;
    if (granted) host.grant(1);
    int texture = 0;
    const books::Request request{1, 100, {}, 12, true, {{&texture}}};
    source_exists = true;
    host.begin(request, 1000, resolve_target, resolve_source, alive);
    if (granted) {
      const auto frame = host.sample(m.snapshot(1, 1), 1001, fixed_texture, read, alive);
      check(frame && host.take(1, *frame, true).size() == 1, "live source is announced");
      // Also leave a queued replacement when the shared frame source is freed.
      host.begin(request, 2000, resolve_target, resolve_source, alive);
    } else {
      host.bind_pending(1001, resolve_target);
    }
    const auto before = reads;
    source_exists = false;
    if (granted) {
      const auto frame = host.sample(m.snapshot(2, 2), 2001, fixed_texture, read, alive);
      const auto events = frame ? host.take(1, *frame, false) : std::vector<books::Event>{};
      check(events.size() == 1 && events.front().cancel && events.front().id == 1,
            "losing a live and pending source emits only the cancel");
    } else {
      host.cancel(999, resolve_target, alive);
    }
    check(std::get<std::int64_t>(host.state().at("live_flipbooks").data) == 0 &&
              std::get<std::int64_t>(host.state().at("retired").data) == 1 && reads == before,
          "a dead page retires without reading its image");
  }

  books::Host idle;
  source_exists = true;
  int texture = 0;
  for (std::uint64_t rid = 300; rid < 800; ++rid) {
    create(rid);
    idle.begin({static_cast<std::int64_t>(rid), rid, {}, 12, true, {{&texture}}}, 3000,
               resolve_target, resolve_source, alive);
    m.free_rid(rid, 1);
  }
  check(std::get<std::int64_t>(idle.state().at("live_flipbooks").data) == 1 &&
            std::get<std::int64_t>(idle.state().at("retired").data) == 499,
        "removed items are swept on later idle begins");
  idle.bind_pending(3001, resolve_target);
  check(std::get<std::int64_t>(idle.state().at("live_flipbooks").data) == 0,
        "binding retires an item removed before the end of its own capture frame");
}

void test_flipbook_replacement_cancels_previous_id() {
  namespace books = grc::rs::flipbooks;
  enum class Replacement { FreedSource, CoalescedContent, StillLive };
  const auto run = [](Replacement replacement, const std::string &scenario) {
    Mirror m;
    bind_root(&m);
    m.canvas_item_create(100, 1);
    m.set_parent(100, kRootCanvas, 1);
    m.texture_2d_placeholder_create(200, 1);
    const auto draw = [&](const Color4 &color, std::uint64_t frame) {
      m.clear(100, frame);
      m.add_texture_rect(100, kRect, 200, false, color, false, frame);
    };
    draw(kRed, 1);

    books::Host host;
    host.grant(1);
    std::uint64_t old_page = 201, new_page = 202;
    bool new_page_alive = true;
    const auto target = [&](std::uint64_t rid, books::Target &out) -> std::string {
      return m.flipbook_target(rid, &out) && out.item ? "" : "invalid-target";
    };
    const auto source = [](const books::FrameRequest &frame, books::Source &out) -> std::string {
      const auto rid = *static_cast<std::uint64_t *>(frame.texture);
      out = {rid, {0, 0, 16, 16}, 16, 16, rid};
      return {};
    };
    const auto alive = [&](const books::Source &frame) { return frame.rid != new_page || new_page_alive; };
    const auto sample = [&](std::uint64_t frame) {
      return host.sample(m.snapshot(frame, frame), frame * 1000,
          [&](std::uint64_t rid) { return m.flipbook_texture_id(rid); },
          [](const books::Source &) { return books::ImageRead{}; }, alive);
    };
    host.begin({7, 100, {}, 12, true, {{&old_page}}}, 1000, target, source, alive);
    const auto first = sample(1);
    const auto initial = first ? host.take(1, *first, true) : std::vector<books::Event>{};
    check(initial.size() == 1 && initial[0].id == 7 && !initial[0].cancel, scenario + ": viewer receives begin 7");

    if (replacement == Replacement::CoalescedContent) draw(kGreen, 2);
    host.begin({8, 100, {}, 12, true, {{&new_page}}}, 2000, target, source, alive);
    if (replacement == Replacement::FreedSource) new_page_alive = false;
    if (replacement == Replacement::CoalescedContent) {
      // Capture binds book 8 to the green draw while the viewer is waiting for credit.
      const auto missed = sample(2);
      check(missed && missed->live.size() == 1 && missed->live.front().id == 8,
            scenario + ": the skipped frame binds book 8");
      draw(kRed, 3);
    }
    const auto next = sample(3);
    const auto events = next ? host.take(1, *next, false) : std::vector<books::Event>{};
    const bool cancels_replacement = replacement != Replacement::StillLive;
    check(events.size() == 2 && events[0].id == 7 && events[0].cancel &&
              events[1].id == 8 && events[1].cancel == cancels_replacement,
          scenario + (cancels_replacement ? ": expected cancel 7 then cancel 8" : ": expected cancel 7 then begin 8"));
  };

  run(Replacement::FreedSource, "replacement source freed");
  run(Replacement::CoalescedContent, "replacement content coalesced");
  run(Replacement::StillLive, "replacement stays live");
}

void test_flipbook_atlas_regions() {
  namespace books = grc::rs::flipbooks;
  Rect4 out;
  std::optional<Rect4> destination;
  const auto source_rect = [&](const std::vector<books::AtlasRegion> &layers) {
    destination.reset();
    return books::frame_rects(32, 16, layers, out, destination);
  };
  check(source_rect({}).empty() && out == Rect4{0, 0, 32, 16} && !destination,
        "plain flip-book frames use the whole page and leave the destination to binding");
  const books::AtlasRegion inner{{10, 8, 4, 4}, {}};
  const books::AtlasRegion outer{{2, 0, 2, 2}, {}};
  check(source_rect({inner}).empty() && out == Rect4{10, 8, 4, 4},
        "single atlas frames use the regional source");
  check(source_rect({{{0, 0, 0, 4}, {1, 0, 1, 0}}}).empty() &&
            out == Rect4{0, 0, 32, 4}, "single atlases preserve whole-axis and margin handling");
  check(source_rect({inner, outer}).empty() && out == Rect4{12, 8, 2, 2},
        "contained nested atlas frames accumulate offsets");
  auto inset = inner;
  inset.margin = {1, 0, 1, 0};
  check(source_rect({inset, outer}) == "unsupported-nested-atlas",
        "nested atlas frames with an inner margin are rejected");
  auto clipped = outer;
  clipped.region[2] = 3;
  check(source_rect({inner, clipped}) == "unsupported-nested-atlas",
        "nested atlas frames requiring clipping are rejected");

  const auto draw_rect = [&](Rect4 rect, const std::vector<books::AtlasRegion> &layers,
                             Rect4 expected_source, Rect4 expected_destination) {
    destination = rect;
    return books::frame_rects(32, 16, layers, out, destination).empty() &&
           out == expected_source && destination == expected_destination;
  };
  check(draw_rect({2, 3, 32, 16}, {}, {0, 0, 32, 16}, {2, 3, 32, 16}),
        "an explicit plain frame keeps its requested destination");
  check(draw_rect({2, 3, 4, 4}, {inner}, {10, 8, 4, 4}, {2, 3, 4, 4}) &&
            draw_rect({2, 3, 4, 4}, {{{6, 8, 4, 4}, {}}}, {6, 8, 4, 4}, {2, 3, 4, 4}),
        "equal untrimmed frame sizes keep the same destination");
  check(draw_rect({20, 30, 20, 24}, {{{1, 2, 7, 8}, {2, 1, 3, 4}}},
                  {1, 2, 7, 8}, {24, 32, 14, 16}) &&
            draw_rect({20, 30, 20, 24}, {{{2, 3, 8, 6}, {1, 4, 2, 6}}},
                      {2, 3, 8, 6}, {22, 38, 16, 12}),
        "trimmed frames scale and offset within a shared logical size");
  check(draw_rect({20, 30, 10, 12}, {{{1, 2, 7, 8}, {2, 1, 3, 4}}},
                  {1, 2, 7, 8}, {22, 31, 7, 8}) &&
            draw_rect({20, 30, 4, 4}, {inner}, {10, 8, 4, 4}, {20, 30, 4, 4}),
        "frames with different logical sizes keep distinct destinations");
  check(draw_rect({20, 30, 20, 30}, {{{1, 2, 7, 8}, {2, -1, 3, 2}}},
                  {1, 3, 7, 7}, {24, 30, 14, 21}),
        "the atlas region clips the shifted logical source and scales the surviving portion");
  check(draw_rect({2, 3, 6, 4}, {inner, outer}, {12, 8, 2, 2}, {2, 3, 6, 4}),
        "an explicit contained nested atlas maps through both layers");
  destination = Rect4{0, 0, 2, 2};
  check(books::frame_rects(32, 16, {{{0, 0, 2, 2}, {-3, 0, 0, 0}}},
                          out, destination) == "invalid-frame",
        "an empty clipped atlas region is rejected");
}

void test_append_on_same_parent() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);  // 1
  m.canvas_item_create(101, 1);  // 2
  m.canvas_item_create(102, 1);  // 3
  m.set_parent(100, kRootCanvas, 1);
  m.set_parent(101, kRootCanvas, 1);
  m.set_parent(102, 100, 1);  // item 3 under item 1
  Snapshot s = m.snapshot(1, 1).state;
  check(canvas(s, 1)->items == ids({1, 2}), "root canvas lists 1, 2 in append order");
  check(item(s, 1)->children == ids({3}), "item 1 lists child 3");
  check(item(s, 3)->parent.kind == ParentKind::Item && item(s, 3)->parent.id == 1,
        "item 3's parent is item 1");
  check(item(s, 1)->parent.kind == ParentKind::Canvas && item(s, 1)->parent.id == 1,
        "item 1's parent is canvas 1");

  // renderer_canvas_cull.cpp:569-598: setting the same parent again removes
  // and re-appends.
  m.set_parent(100, kRootCanvas, 2);
  s = m.snapshot(2, 2).state;
  check(canvas(s, 1)->items == ids({2, 1}), "re-parenting to the same canvas appends at the end");

  // Move item 3 from item 1 to the root canvas, then detach item 2.
  m.set_parent(102, kRootCanvas, 3);
  m.set_parent(101, 0, 3);
  s = m.snapshot(3, 3).state;
  check(item(s, 1)->children.empty(), "item 3 left item 1's list");
  check(canvas(s, 1)->items == ids({1, 3}), "root lists 1, 3; detached item 2 is in no list");
  check(item(s, 2)->parent.kind == ParentKind::None, "a null parent detaches");
}

void test_free_canvas_and_item() {
  Mirror m;
  bind_root(&m);
  m.canvas_create(200, 1);       // canvas 2
  m.canvas_item_create(100, 1);  // 1
  m.canvas_item_create(101, 1);  // 2
  m.canvas_item_create(102, 1);  // 3
  m.canvas_item_create(103, 1);  // 4
  m.set_parent(100, 200, 1);
  m.set_parent(101, 200, 1);
  m.set_parent(102, kRootCanvas, 1);
  m.set_parent(103, 102, 1);

  // Free a canvas: its items lose their parent (renderer_canvas_cull.cpp:2566).
  m.free_rid(200, 2);
  Snapshot s = m.snapshot(1, 2).state;
  check(canvas(s, 2) == nullptr, "freed canvas 2 is gone");
  check(item(s, 1)->parent.kind == ParentKind::None && item(s, 2)->parent.kind == ParentKind::None,
        "the freed canvas's items are detached");

  // Free an item: it leaves its parent's list and its children are orphaned
  // (:2585-2600).
  m.free_rid(102, 3);
  s = m.snapshot(2, 3).state;
  check(item(s, 3) == nullptr, "freed item 3 is gone");
  check(canvas(s, 1)->items.empty(), "freed item 3 left the root canvas's list");
  check(item(s, 4)->parent.kind == ParentKind::None, "freed item 3's child is detached");

  // A freed RID is unknown afterwards.
  m.set_visible(102, false, 4);
  s = m.snapshot(3, 4).state;
  check(has_failure(s, FailureReason::PreExistingObject), "a call on a freed item's RID fails");

  // free() of an unknown RID (a texture, a mesh) is counted and ignored.
  Mirror n;
  bind_root(&n);
  n.free_rid(999, 1);
  check(n.stats().free_unknown == 1, "free of an unknown RID is counted");
  check(n.snapshot(1, 1).state.failures.empty(), "free of an unknown RID is not a failure");

  // Freeing the root canvas keeps canvas 1 in every snapshot.
  n.canvas_item_create(100, 1);
  n.set_parent(100, kRootCanvas, 1);
  n.free_rid(kRootCanvas, 2);
  s = n.snapshot(2, 2).state;
  check(canvas(s, 1) != nullptr && canvas(s, 1)->items.empty(),
        "a freed root canvas stays as canvas 1 with no items");
  check(item(s, 1)->parent.kind == ParentKind::None, "its item is detached");
}

void test_content_versions() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.clear(100, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  Snapshot s = m.snapshot(1, 1).state;
  const auto *it = item(s, 1);
  const auto version = it->content_version;
  check(version == grc::rs::command_list_digest(it->commands.vector()),
        "clear and add_rect publish the digest of the new command list");
  check(it->commands.size() == 1 && it->commands[0].kind == CommandKind::AddRect &&
            it->commands[0].rect == kRect && it->commands[0].color == kRed &&
            !it->commands[0].antialiased,
        "add_rect is recorded with its rect, colour and antialiased flag");

  // A transform-only change does not touch content_version.
  m.set_transform(100, {1, 0, 0, 1, 288, 96}, 2);
  s = m.snapshot(2, 2).state;
  check(item(s, 1)->content_version == version, "set_transform leaves content_version alone");
  check(item(s, 1)->xform[4] == 288.0f && item(s, 1)->xform[5] == 96.0f, "transform stored");

  m.clear(100, 3);
  m.add_rect(100, kRect, kGreen, true, 3);
  s = m.snapshot(3, 3).state;
  check(item(s, 1)->content_version != version, "a changed command list changes content_version");
  check(item(s, 1)->commands.size() == 1 && item(s, 1)->commands[0].color == kGreen &&
            item(s, 1)->commands[0].antialiased,
        "clear empties the commands before the new add_rect");
}

void test_setters() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_modulate(100, {0.5f, 0.5f, 0.5f, 1}, 1);
  m.set_self_modulate(100, kRed, 1);
  m.set_visible(100, false, 1);
  m.set_clip(100, true, 1);
  m.set_custom_rect(100, true, {1, 2, 3, 4}, 1);
  m.set_visibility_layer(100, 1, 1);
  m.set_z_index(100, -3, 1);
  m.set_draw_index(100, 7, 1);
  m.set_z_relative(100, false, 1);
  m.set_behind(100, true, 1);
  const Snapshot s = m.snapshot(1, 1).state;
  const auto *it = item(s, 1);
  check(it->modulate == Color4{0.5f, 0.5f, 0.5f, 1}, "modulate stored");
  check(it->self_modulate == kRed, "self_modulate stored");
  check(!it->visible && it->clip, "visible and clip stored");
  check(it->custom_rect && it->custom_rect_rect == Rect4{1, 2, 3, 4}, "custom rect stored");
  check(it->visibility_layer == 1 && it->z_index == -3 && it->draw_index == 7,
        "visibility_layer, z_index and draw_index stored");
  check(!it->z_relative && it->behind, "z_relative and behind stored");
  check(s.failures.empty(), "setters on a known item do not fail");
}

void test_unsupported_and_material() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);  // 1
  m.canvas_item_create(101, 1);  // 2
  m.add_rect(101, kRect, kRed, false, 1);
  m.add_unsupported(101, "canvas_item_add_line", 1);
  m.add_unsupported(101, "canvas_item_add_circle", 1);
  m.add_unsupported(101, "canvas_item_add_line", 1);
  m.set_material(101, 0x77, 1);
  m.add_unsupported(100, "canvas_item_add_polygon", 1);
  Snapshot s = m.snapshot(1, 1).state;

  const auto *two = item(s, 2);
  check(two->commands.size() == 4 && two->commands[1].kind == CommandKind::Unsupported &&
            two->commands[1].name == "canvas_item_add_line" &&
            two->commands[2].name == "canvas_item_add_circle",
        "unsupported commands keep their place in command order");
  check(two->content_version == grc::rs::command_list_digest(two->commands.vector()),
        "content_version covers the recorded draw commands");
  check(has_material_entry(s, 2), "an unknown material RID gives an unknown-material entry");
  check(!item(s, 2)->has_material, "an unknown material RID is material: null on the wire");

  // Item order, then op order (byte order); one entry per distinct name.
  check(s.unsupported.size() == 4, "4 de-duplicated unsupported entries");
  if (s.unsupported.size() == 4) {
    const auto &u = s.unsupported;
    check(u[0].has_item && u[0].item == 1 && u[0].op == "canvas_item_add_polygon" &&
              u[0].reason == UnsupportedReason::UnsupportedOp,
          "item 1 first");
    check(u[1].item == 2 && u[1].op == "canvas_item_add_circle", "item 2: add_circle");
    check(u[2].item == 2 && u[2].op == "canvas_item_add_line", "item 2: add_line once");
    check(u[3].item == 2 && u[3].op == "canvas_item_set_material" &&
              u[3].reason == UnsupportedReason::UnknownMaterial,
          "item 2: set_material, unknown-material, sorted among the ops");
  }
  check(s.failures.empty(), "unsupported is not a capture failure");

  m.set_material(101, 0, 2);
  m.clear(101, 2);
  s = m.snapshot(2, 2).state;
  check(!has_material_entry(s, 2), "a null material clears the unknown-material entry");
  check(s.unsupported.size() == 1 && s.unsupported[0].item == 1,
        "only item 1's add_polygon is left after clear + null material");
}

// An item whose own material is unknown still follows use_parent_material, so a decoder requires
// `unsupported-material` beside `unknown-material` when the parent's material is unsupported.
void test_unknown_material_with_parent_material() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);  // 1: the parent
  m.canvas_item_create(101, 1);  // 2: the child
  m.set_parent(101, 100, 1);
  m.material_create(0x500, 1);
  m.set_material(100, 0x500, 1);
  m.set_material(101, 0x77, 1);  // never created: unknown
  m.set_use_parent_material(101, true, 1);
  const auto entries = [](const Snapshot &s) {
    std::vector<Entry> out;
    for (const Entry &e : item_entries(s)) {
      if (e.item == 2) out.push_back(e);
    }
    return out;
  };
  const Entry unknown{2, "canvas_item_set_material", UnsupportedReason::UnknownMaterial};
  const Entry unsupported{2, "canvas_item_set_material", UnsupportedReason::UnsupportedMaterial};
  check(entries(m.snapshot(1, 1).state) == std::vector<Entry>{unknown},
        "a supported parent material leaves only unknown-material");
  // The later snapshots are incremental: only the parent's material moves.
  m.material_set_shader(0x500, 0x999, 2);  // unknown shader: the material turns unsupported
  check(entries(m.snapshot(2, 2).state) == (std::vector<Entry>{unknown, unsupported}),
        "an unsupported parent material adds unsupported-material, after unknown-material");
  m.material_set_shader(0x500, 0, 3);
  check(entries(m.snapshot(3, 3).state) == std::vector<Entry>{unknown},
        "a supported parent material removes it again");
}

void test_viewport_hooks() {
  Mirror m;
  bind_root(&m);
  m.canvas_create(200, 1);  // canvas 2
  // The root viewport with the root canvas: attached already, xform stored.
  m.viewport_attach_canvas(kRootViewport, kRootCanvas, 1);
  m.viewport_set_canvas_transform(kRootViewport, kRootCanvas, {2, 0, 0, 2, 5, 6}, 1);
  Snapshot s = m.snapshot(1, 1).state;
  check(s.unsupported.empty() && s.failures.empty(), "root attach and transform are supported");
  check(canvas(s, 1)->xform == Xform{2, 0, 0, 2, 5, 6}, "root canvas transform stored");

  // A second canvas on the root viewport (G6b, render-stream/6): attached and supported, no
  // extra-canvas; at the attach default (0,0) it ties with the root canvas until its stacking
  // lands.
  m.viewport_attach_canvas(kRootViewport, 200, 2);
  m.viewport_set_canvas_transform(kRootViewport, 200, {1, 0, 0, 1, 3, 4}, 2);
  s = m.snapshot(2, 2).state;
  check(s.unsupported.size() == 1 && !s.unsupported[0].has_item &&
            s.unsupported[0].op == "viewport_set_canvas_stacking" &&
            s.unsupported[0].reason == UnsupportedReason::CanvasStackingTie,
        "an extra canvas at the attach default (0,0) ties with the root: canvas-stacking-tie");
  m.viewport_set_canvas_stacking(kRootViewport, 200, 1, 0, 2);
  // A non-root viewport: non-root-viewport for both ops, mirror unchanged.
  m.viewport_attach_canvas(0x9999, 200, 2);
  m.viewport_set_canvas_transform(0x9999, kRootCanvas, {9, 9, 9, 9, 9, 9}, 2);
  m.viewport_attach_canvas(0x9999, 200, 2);  // de-duplicated
  s = m.snapshot(2, 2).state;
  check(canvas(s, 2)->attached && canvas(s, 2)->xform == Xform{1, 0, 0, 1, 3, 4} &&
            canvas(s, 2)->layer == 1 && canvas(s, 2)->sublayer == 0,
        "the extra canvas is attached, its transform and stacking stored");
  check(canvas(s, 1)->xform == Xform{2, 0, 0, 2, 5, 6},
        "a non-root viewport's transform does not touch the root canvas");
  check(s.unsupported.size() == 2, "2 session-level entries (the tie is gone)");
  if (s.unsupported.size() == 2) {
    check(s.unsupported[0].op == "viewport_attach_canvas" &&
              s.unsupported[0].reason == UnsupportedReason::NonRootViewport,
          "first observed: attach on a non-root viewport");
    check(s.unsupported[1].op == "viewport_set_canvas_transform" &&
              s.unsupported[1].reason == UnsupportedReason::NonRootViewport,
          "then transform on a non-root viewport");
  }
  check(s.failures.empty(), "unsupported viewport use is not a failure");

  // Session-level entries come before item-level ones and stay after the
  // extra canvas is freed.
  m.canvas_item_create(100, 3);
  m.add_unsupported(100, "canvas_item_add_mesh", 3);
  m.free_rid(200, 3);
  s = m.snapshot(3, 3).state;
  check(s.unsupported.size() == 3 && !s.unsupported[1].has_item && s.unsupported[2].has_item,
        "session-level entries first, sticky, then item-level");

  // An unknown canvas on the root viewport is pre-existing-object.
  Mirror n;
  bind_root(&n);
  n.viewport_set_canvas_transform(kRootViewport, 0x5555, kRootXform, 4);
  s = n.snapshot(1, 4).state;
  check(has_failure(s, FailureReason::PreExistingObject) &&
            s.failures[0].detail == "rid=21845 op=viewport_set_canvas_transform frame=4",
        "unknown canvas on the root viewport -> pre-existing-object with rid/op/frame detail");
}

void test_unknown_rid() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  // A Node2D constructed before arming enters the tree: set_parent names an
  // item the mirror never saw.
  m.set_parent(0xABC, kRootCanvas, 1);
  m.set_transform(0xDEF, kRootXform, 2);  // a second unknown: not recorded again
  m.set_parent(100, 0x777, 3);            // unknown parent: not recorded again either
  Snapshot s = m.snapshot(1, 3).state;
  check(s.status() == grc::rs2::TransactionStatus::CaptureFailure, "status capture-failure");
  check(s.failures.size() == 1 && s.failures[0].reason == FailureReason::PreExistingObject &&
            s.failures[0].detail == "rid=2748 op=canvas_item_set_parent frame=1",
        "pre-existing-object names the first event only");
  check(item(s, 1)->parent.kind == ParentKind::None, "a call with an unknown parent changes nothing");

  // Sticky: still there after more good calls.
  m.set_visible(100, false, 4);
  s = m.snapshot(2, 4).state;
  check(s.failures.size() == 1 && !item(s, 1)->visible, "sticky, and good calls still apply");

  // An unknown parent alone is also pre-existing-object.
  Mirror n;
  bind_root(&n);
  n.canvas_item_create(100, 1);
  n.set_parent(100, 0x777, 5);
  s = n.snapshot(1, 5).state;
  check(s.failures.size() == 1 && s.failures[0].detail == "rid=1911 op=canvas_item_set_parent frame=5",
        "unknown parent RID -> pre-existing-object");
}

void test_root_query_failure() {
  Mirror m;
  m.reset();
  m.set_root(0, 0, {0, 0, 0, 0, 0, 0});
  m.fail_root_query("Viewport.get_world_2d");
  m.fail_root_query("again");
  m.canvas_item_create(100, 1);
  const Snapshot s = m.snapshot(1, 1).state;
  check(s.failures.size() == 1 && s.failures[0].reason == FailureReason::RootQueryFailed &&
            s.failures[0].detail == "Viewport.get_world_2d",
        "root-query-failed is sticky and keeps the first detail");
  check(canvas(s, 1) != nullptr, "canvas 1 still exists after a failed root query");
  // With no root viewport bound, every viewport is non-root.
  m.viewport_attach_canvas(0, 0, 1);
  check(m.snapshot(2, 1).state.unsupported.size() == 1, "zero viewport RID never matches the root");
}

void test_omit_update() {
  Mirror m;
  bind_root(&m);
  m.set_drop_frame(21);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  const Snapshot before = m.snapshot(1, 20).state;

  // Frame 21: every mutation is dropped, identity bookkeeping is kept.
  m.clear(100, 21);
  m.add_rect(100, kRect, kGreen, false, 21);
  m.set_transform(100, {1, 0, 0, 1, 50, 50}, 21);
  m.set_modulate(100, kRed, 21);
  m.set_self_modulate(100, kRed, 21);
  m.set_visible(100, false, 21);
  m.set_clip(100, true, 21);
  m.set_custom_rect(100, true, kRect, 21);
  m.set_visibility_layer(100, 2, 21);
  m.set_z_index(100, 5, 21);
  m.set_draw_index(100, 9, 21);
  m.set_material(100, 0x77, 21);
  m.add_unsupported(100, "canvas_item_add_circle", 21);
  m.set_parent(100, 0, 21);
  m.viewport_set_canvas_transform(kRootViewport, kRootCanvas, {3, 0, 0, 3, 0, 0}, 21);
  m.canvas_item_create(101, 21);  // kept
  m.canvas_item_create(102, 21);  // kept, then freed in the same frame
  m.free_rid(102, 21);
  // A call naming the frame-21 item later is still known: no pre-existing failure.
  m.set_parent(101, kRootCanvas, 22);
  const Snapshot after = m.snapshot(2, 22).state;

  const auto *a = item(after, 1);
  const auto *b = item(before, 1);
  check(a->content_version == b->content_version && a->commands.size() == 1 &&
            a->commands[0].color == kRed,
        "frame-21 clear/add_rect dropped");
  check(a->xform == b->xform && a->modulate == b->modulate &&
            a->self_modulate == b->self_modulate && a->visible && !a->clip && !a->custom_rect &&
            a->visibility_layer == b->visibility_layer && a->z_index == 0 &&
            a->draw_index == 0 && !has_material_entry(after, 1),
        "frame-21 setters dropped");
  check(a->parent.kind == ParentKind::Canvas, "frame-21 set_parent dropped");
  check(canvas(after, 1)->xform == kRootXform, "frame-21 canvas transform dropped");
  check(item(after, 2) != nullptr && item(after, 3) == nullptr,
        "frame-21 create and free are kept (item 2 lives, item 3 created and freed)");
  check(canvas(after, 1)->items == ids({1, 2}), "the frame-22 parent call on item 2 applies");
  check(after.failures.empty(), "omit-update never becomes a pre-existing-object failure");
  check(m.stats().dropped_omit_update == 15, "15 mutations dropped");

  m.set_drop_frame(0);
  m.set_z_index(100, 5, 21);
  check(item(m.snapshot(3, 23).state, 1)->z_index == 5, "drop frame 0 disables the sabotage");
}

void test_capacity() {
  Mirror m;
  bind_root(&m);
  for (uint64_t i = 0; i < grc::rs2::kMaxLiveItems; ++i) {
    m.canvas_item_create(1000 + i, 1);
  }
  Snapshot s = m.snapshot(1, 1).state;
  check(s.items.size() == grc::rs2::kMaxLiveItems && s.failures.empty(),
        "exactly the cap of live items is fine");
  const uint64_t over = 1000 + grc::rs2::kMaxLiveItems;
  m.canvas_item_create(over, 2);
  m.set_parent(over, kRootCanvas, 2);  // untracked: ignored, not pre-existing
  m.add_rect(over, kRect, kRed, false, 2);
  s = m.snapshot(2, 2).state;
  check(s.items.size() == grc::rs2::kMaxLiveItems, "the item over the cap is not tracked");
  check(s.failures.size() == 1 && s.failures[0].reason == FailureReason::MirrorCapacity,
        "live items over the cap -> mirror-capacity only (no pre-existing-object)");
  check(m.stats().ignored_untracked == 2, "calls on the untracked item are counted");
  m.free_rid(over, 3);
  check(m.stats().free_unknown == 0, "freeing the untracked item is not an unknown free");

  // Freeing one makes room again, but the failure is sticky.
  m.free_rid(1000, 4);
  m.canvas_item_create(9, 4);
  s = m.snapshot(3, 4).state;
  check(s.items.size() == grc::rs2::kMaxLiveItems && s.items.back().id ==
                                                         grc::rs2::kMaxLiveItems + 1,
        "after a free there is room; the new item gets the next id");
  check(s.failures.size() == 1, "mirror-capacity is sticky");

  Mirror n;
  bind_root(&n);
  n.canvas_item_create(100, 1);
  for (size_t i = 0; i < grc::rs2::kMaxCommandsPerItem; ++i) {
    n.add_rect(100, kRect, kRed, false, 1);
  }
  s = n.snapshot(1, 1).state;
  check(s.failures.empty() && item(s, 1)->commands.size() == grc::rs2::kMaxCommandsPerItem,
        "exactly the command cap is fine");
  const auto cap_version = item(s, 1)->content_version;
  n.add_rect(100, kRect, kGreen, false, 2);
  n.add_unsupported(100, "canvas_item_add_line", 2);
  s = n.snapshot(2, 2).state;
  check(item(s, 1)->commands.size() == grc::rs2::kMaxCommandsPerItem,
        "commands over the cap are dropped");
  check(item(s, 1)->content_version == cap_version,
        "dropped commands leave content_version unchanged");
  check(s.failures.size() == 1 && s.failures[0].reason == FailureReason::MirrorCapacity &&
            s.failures[0].detail == "commands > 1024 item=1 frame=2",
        "commands over the cap -> mirror-capacity");
}

void test_process_wide_gate() {
  using namespace grc::rs;
  check(!mirror_enabled(), "the process-wide mirror starts disabled");
  mirror_enable(true);
  check(mirror_enabled(), "enabled");
  mirror_set_root(kRootViewport, kRootCanvas, kRootXform);
  mirror_instance().canvas_item_create(100, 1);
  mirror_set_drop_frame(5);
  mirror_instance().set_z_index(100, 3, 5);
  Snapshot s = mirror_snapshot(1, 1).state;
  check(s.items.size() == 1 && s.items[0].z_index == 0, "mirror_set_drop_frame applies");
  mirror_enable(true);  // already enabled: no reset
  check(mirror_snapshot(2, 2).state.items.size() == 1, "re-enabling while enabled keeps the state");
  mirror_enable(false);
  check(mirror_snapshot(3, 3).state.items.size() == 1, "disabling keeps the state readable");
  mirror_enable(true);
  s = mirror_snapshot(4, 4).state;
  check(s.items.empty() && s.canvases.size() == 1, "enabling from disabled starts a new session");
  mirror_fail_root_query("Engine.get_main_loop");
  check(mirror_snapshot(5, 5).state.failures.size() == 1, "mirror_fail_root_query");
  check(mirror_stats().live_canvases == 1, "mirror_stats");
  mirror_enable(false);
}

// HTR: the texture-release hot line's mirror bits (rs_texture_release.h kMirrorStreaming,
// kMirrorOmitArmed) follow the process-wide mirror through its three writers (mirror_enable, the
// omit-op setter, reset), and only it writes them.
void test_release_hot_bits_follow_mirror() {
  using namespace grc::rs;
  const auto bits = [] { return texture_release_mirror_bits(); };
  check(!mirror_enabled() && bits() == 0, "disabled: no mirror bits");
  mirror_enable(true);
  check(bits() == kMirrorStreaming, "enable sets kMirrorStreaming");
  mirror_set_omit_op("texture_2d_create", 0);
  check(bits() == (kMirrorStreaming | kMirrorOmitArmed) &&
            mirror_instance().omits("texture_2d_create", 0),
        "arming the omit-op sets kMirrorOmitArmed, and the mirror still decides");
  {
    Mirror scratch;  // not the process-wide mirror: neither its reset nor its setter writes
    scratch.set_omit_op("", 0);
    scratch.reset();
    check(bits() == (kMirrorStreaming | kMirrorOmitArmed), "a scratch mirror never clears it");
  }
  mirror_set_omit_op("", 0);
  check(bits() == kMirrorStreaming && !mirror_instance().omits("texture_2d_create", 0),
        "disarming clears kMirrorOmitArmed");
  {
    Mirror scratch;
    scratch.set_omit_op("texture_2d_create", 0);
    check(bits() == kMirrorStreaming, "a scratch mirror never sets it");
  }
  mirror_set_omit_op("texture_2d_create", 3);
  mirror_enable(false);
  check(bits() == kMirrorOmitArmed && !mirror_enabled(),
        "disable clears kMirrorStreaming; the omit-op stays armed, so its bit stays");
  mirror_enable(true);  // off -> on resets the session, the sabotage with it
  check(bits() == kMirrorStreaming && !mirror_instance().omits("texture_2d_create", 5),
        "the enable's reset clears kMirrorOmitArmed");
  mirror_set_omit_op("texture_2d_create", 0);
  mirror_instance().reset();
  check(bits() == kMirrorStreaming, "reset clears kMirrorOmitArmed");
  mirror_enable(false);
  check(bits() == 0, "disabled again: no mirror bits");

  // The disable order, watched from another thread: once it reads the mirror disabled it must
  // read kMirrorStreaming clear too (cleared before the flag flips), so a create racing the
  // disable keeps its image. Each round enables with the watcher parked, then disables under it.
  std::atomic<int> round{0};
  std::atomic<bool> watching{false};
  std::atomic<int> violations{0};
  constexpr int kRounds = 2000;
  std::thread watcher([&] {
    for (int r = 1; r <= kRounds; ++r) {
      while (round.load(std::memory_order_acquire) != r) {
      }
      watching.store(true, std::memory_order_release);
      for (;;) {
        const bool enabled = mirror_enabled();
        const std::uint32_t b = texture_release_mirror_bits();
        if (!enabled) {
          if ((b & kMirrorStreaming) != 0) violations.fetch_add(1);
          break;
        }
      }
      watching.store(false, std::memory_order_release);
    }
  });
  for (int r = 1; r <= kRounds; ++r) {
    while (watching.load(std::memory_order_acquire)) {
    }
    mirror_enable(true);
    round.store(r, std::memory_order_release);
    while (!watching.load(std::memory_order_acquire)) {
    }
    mirror_enable(false);
  }
  watcher.join();
  check(violations.load() == 0, "no reader sees the mirror disabled with kMirrorStreaming set");
  check(!mirror_enabled() && bits() == 0, "the race rounds end disabled");
}

// the persistent item and canvas tables. A static snapshot shares
// every chunk with the last one and visits no item; a same-value setter republishes nothing; a
// real change replaces one entry of one chunk; ties, item-level entries and removals follow the
// changes; the shadow oracle agrees, and catches both sabotages.
std::uint64_t g_expected_shadow_mismatches = 0;

void build_hc4a_scene(Mirror *m) {
  bind_root(m);
  for (uint64_t i = 0; i < 200; ++i) {
    const uint64_t rid = 0x5000 + i;
    m->canvas_item_create(rid, 1);
    m->set_parent(rid, kRootCanvas, 1);
    if (i % 2 == 0) {
      m->add_rect(rid, kRect, kRed, false, 1);
    }
    m->set_draw_index(rid, static_cast<int32_t>(i), 1);
  }
}

void test_hc4a_persistent_tables() {
  Mirror m;
  build_hc4a_scene(&m);
  const Snapshot a = m.snapshot(1, 1).state;
  check(a.items.size() == 200 && a.items.chunks().size() == 4, "200 items in 4 chunks of 64 ids");
  check(a.items[63].id == 64 && a.items[64].id == 65 && a.items.back().id == 200,
        "indexing crosses chunks in id order");
  const auto visited0 = m.stats().hc_items_visited;
  const Snapshot b = m.snapshot(2, 2).state;
  check(b.items.shares(a.items) && b.canvases.shares(a.canvases),
        "a static snapshot shares every item and canvas chunk");
  check(m.stats().hc_items_visited == visited0, "a static snapshot visits no item");
  const grc::rs2::Transaction still = grc::rs2::make_patch(a, b);
  check(still.items.empty() && still.removed_items.empty() && still.canvases.empty(),
        "a static patch is empty");

  // A same-value setter: visited, not republished.
  const auto republished0 = m.stats().hc_items_republished;
  m.set_transform(0x5007, kRootXform, 3);
  const Snapshot c = m.snapshot(3, 3).state;
  check(m.stats().hc_items_republished == republished0 && c.items.shares(b.items),
        "a same-value setter republishes nothing");

  // A real change: one entry of one chunk.
  Xform moved = kRootXform;
  moved[4] = 5.0f;
  m.set_transform(0x5000 + 70, moved, 4);  // id 71: chunk 1
  const Snapshot d = m.snapshot(4, 4).state;
  check(d.items.chunks()[0] == c.items.chunks()[0] && d.items.chunks()[2] == c.items.chunks()[2] &&
            d.items.chunks()[1] != c.items.chunks()[1],
        "a change replaces its own chunk only");
  check(d.items.chunks()[1]->entries[0] == c.items.chunks()[1]->entries[0],
        "the other entries of a changed chunk stay shared");
  const grc::rs2::Transaction one = grc::rs2::make_patch(c, d);
  check(one.items.size() == 1 && one.items[0].state.id == 71 && one.items[0].commands_null,
        "the patch carries the one moved item");
  check(item(c, 71)->xform[4] == 0.0f, "an earlier snapshot keeps its entry");

  // Ties follow draw-index changes (two drawing items at one index), and leave with them.
  m.set_draw_index(0x5000 + 4, 2, 5);  // id 5 (drawing) joins id 3 (drawing) at index 2
  const Snapshot e = m.snapshot(5, 5).state;
  check(ties(e) == std::vector<Entry>{tie(3)}, "a draw-index tie appears at its smallest id");
  m.set_draw_index(0x5000 + 4, 4, 6);
  const Snapshot f = m.snapshot(6, 6).state;
  check(ties(f).empty(), "and leaves with the change");

  // An item-level entry follows its item; a freed item leaves the table and its chunk.
  m.add_unsupported(0x5000 + 130, "canvas_item_add_lcd_texture_rect_region", 7);
  const Snapshot g = m.snapshot(7, 7).state;
  check(item_entries(g).size() == 1 && item_entries(g)[0].item == 131,
        "an unsupported command's entry appears");
  m.free_rid(0x5000 + 130, 8);
  const Snapshot h = m.snapshot(8, 8).state;
  check(item(h, 131) == nullptr && item_entries(h).empty() && h.items.size() == 199,
        "a freed item leaves the table with its entries");
  const grc::rs2::Transaction gone = grc::rs2::make_patch(g, h);
  check(gone.removed_items == std::vector<uint32_t>({131}) && gone.canvases.size() == 1,
        "the patch removes it and lists the root canvas's new item list");
}

void test_hc4a_shadow_sabotages() {
  // hc-skip-dirty: every 16th mark lost, so some item's change never reaches its entry.
  {
    Mirror m;
    m.set_hc_shadow(true);
    m.set_hc_sabotage(true, false);
    build_hc4a_scene(&m);
    Xform moved = kRootXform;
    for (uint64_t frame = 2; frame < 6; ++frame) {
      moved[4] = static_cast<float>(frame);
      for (uint64_t i = 0; i < 40; ++i) {
        m.set_transform(0x5000 + i, moved, frame);
      }
      m.snapshot(frame, frame);
    }
    check(m.stats().hc_dirty_marks_dropped > 0, "hc-skip-dirty drops marks");
    check(m.stats().hc_shadow_mismatches > 0 &&
              m.hc_shadow_failure().rfind("items id ", 0) == 0,
          "the shadow oracle catches hc-skip-dirty (" + m.hc_shadow_failure() + ")");
    g_expected_shadow_mismatches += m.stats().hc_shadow_mismatches;
  }
  // hc-stale-derived: one item keeps its stale item-level entries.
  {
    Mirror m;
    m.set_hc_shadow(true);
    m.set_hc_sabotage(false, true);
    build_hc4a_scene(&m);
    m.snapshot(1, 1);
    m.add_unsupported(0x5000 + 9, "canvas_item_add_lcd_texture_rect_region", 2);
    const Snapshot s = m.snapshot(2, 2).state;
    check(item_entries(s).empty(), "hc-stale-derived keeps the item's stale (empty) entries");
    check(m.hc_shadow_failure().rfind("unsupported id 10", 0) == 0,
          "the shadow oracle catches hc-stale-derived (" + m.hc_shadow_failure() + ")");
    g_expected_shadow_mismatches += m.stats().hc_shadow_mismatches;
  }
  // The honest twin: the same drive with the oracle on finds nothing.
  {
    Mirror m;
    m.set_hc_shadow(true);
    build_hc4a_scene(&m);
    Xform moved = kRootXform;
    for (uint64_t frame = 2; frame < 6; ++frame) {
      moved[4] = static_cast<float>(frame);
      for (uint64_t i = 0; i < 40; ++i) {
        m.set_transform(0x5000 + i, moved, frame);
      }
      m.add_unsupported(0x5000 + frame, "canvas_item_add_lcd_texture_rect_region", frame);
      m.snapshot(frame, frame);
    }
    check(m.stats().hc_shadow_checked == 4 && m.stats().hc_shadow_mismatches == 0,
          "the oracle agrees with an honest mirror (" + m.hc_shadow_failure() + ")");
  }
}

}  // namespace

// Gate 1 (G1a): a node removed from the tree and added back (`D`, steps 8-9 of
// fixtures/gate1) only goes through set_parent(item, RID()) and
// set_parent(item, canvas); its id, state and commands survive, and it is
// re-appended at the end of the canvas list.
void test_detach_reattach_keeps_id() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);  // 1
  m.canvas_item_create(101, 1);  // 2
  m.canvas_item_create(102, 1);  // 3
  m.set_parent(100, kRootCanvas, 1);
  m.set_parent(101, kRootCanvas, 1);
  m.set_parent(102, kRootCanvas, 1);
  m.add_rect(101, kRect, kGreen, false, 1);
  m.set_draw_index(101, 7, 1);
  Snapshot s = m.snapshot(1, 1).state;
  const uint64_t version = item(s, 2)->content_version;

  m.set_parent(101, 0, 81);  // _exit_canvas
  s = m.snapshot(2, 81).state;
  check(item(s, 2) != nullptr, "a detached item keeps its id");
  check(item(s, 2)->parent.kind == ParentKind::None, "a detached item has no parent");
  check(canvas(s, 1)->items == ids({1, 3}), "a detached item is in no list");
  check(item(s, 2)->commands.size() == 1 && item(s, 2)->content_version == version,
        "a detached item keeps its commands and content version");
  check(item(s, 2)->draw_index == 7, "a detached item keeps its draw index");

  m.set_parent(101, kRootCanvas, 91);  // _enter_canvas
  s = m.snapshot(3, 91).state;
  check(item(s, 2) != nullptr && s.items.size() == 3, "re-attaching creates no new id");
  check(item(s, 2)->parent.kind == ParentKind::Canvas && item(s, 2)->parent.id == 1,
        "the re-attached item's parent is canvas 1 again");
  check(canvas(s, 1)->items == ids({1, 3, 2}), "the re-attached item is appended at the end");
  check(s.failures.empty(), "detach and re-attach raise no failure");
}

// Gate 1 (G1a): freeing a raw RenderingServer parent (`Y`, step 8) orphans its
// child (`X`), which stays alive, detached and in no list until its own free.
void test_raw_parent_free_leaves_detached_child() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(300, 1);  // 1: Y
  m.set_parent(300, kRootCanvas, 1);
  m.set_draw_index(300, 1000, 1);
  m.add_rect(300, kRect, kRed, false, 1);
  m.canvas_item_create(301, 1);  // 2: X
  m.set_parent(301, 300, 1);
  m.add_rect(301, kRect, kGreen, false, 1);

  m.free_rid(300, 81);
  Snapshot s = m.snapshot(1, 81).state;
  check(item(s, 1) == nullptr, "the freed parent Y is gone");
  check(item(s, 2) != nullptr, "its child X is still alive");
  check(item(s, 2)->parent.kind == ParentKind::None, "X is detached");
  check(canvas(s, 1)->items.empty(), "Y left the root canvas and X is in no list");
  check(item(s, 2)->commands.size() == 1, "X keeps its commands");
  check(s.failures.empty(), "freeing a parent raises no failure");

  // X can still be addressed by its own RID, and freed later.
  m.set_visible(301, false, 85);
  s = m.snapshot(2, 85).state;
  check(s.failures.empty() && !item(s, 2)->visible, "the orphan is still a known item");
  m.free_rid(301, 91);
  s = m.snapshot(3, 91).state;
  check(s.items.empty(), "freeing the orphan removes it");
  check(m.stats().free_unknown == 0, "neither free was of an unknown RID");
}

// --- gate 1 (G1b2) -------------------------------------------------------------

// z_relative / behind start at the RenderingServer defaults until their setters tap (G1e).
void test_rs_defaults() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  const Snapshot s = m.snapshot(1, 1).state;
  check(item(s, 1)->z_relative && !item(s, 1)->behind,
        "a new item has z_relative true and behind false (RS defaults)");
}

// G1e: canvas_item_set_z_as_relative_to_parent / canvas_item_set_draw_behind_parent.
void test_set_z_relative_and_behind() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_z_relative(100, false, 1);
  m.set_behind(100, true, 1);
  const Snapshot s = m.snapshot(1, 1).state;
  check(!item(s, 1)->z_relative && item(s, 1)->behind,
        "set_z_relative(false) and set_behind(true) are stored");

  Mirror n;
  bind_root(&n);
  n.canvas_item_create(100, 1);
  n.set_omit_op("canvas_item_set_z_as_relative_to_parent", 5);
  n.set_z_relative(100, false, 5);
  n.set_behind(100, true, 5);
  const Snapshot t = n.snapshot(1, 5).state;
  check(item(t, 1)->z_relative && item(t, 1)->behind,
        "omit-op drops only canvas_item_set_z_as_relative_to_parent");
  check(n.stats().dropped_omit_op == 1, "exactly the one matching tap was dropped");
}

// Three top-level items on canvas 1 at RIDs 100.. with one add_rect each.
void drawing_siblings(Mirror *m, int count) {
  for (int i = 0; i < count; ++i) {
    const uint64_t rid = 100 + static_cast<uint64_t>(i);
    m->canvas_item_create(rid, 1);
    m->set_parent(rid, kRootCanvas, 1);
    m->add_rect(rid, kRect, kRed, false, 1);
  }
}

void test_tie_two_siblings() {
  Mirror m;
  bind_root(&m);
  drawing_siblings(&m, 2);
  const Snapshot s = m.snapshot(1, 1).state;
  check(ties(s) == std::vector<Entry>{tie(1)},
        "two drawing siblings at draw_index 0 on canvas 1 -> one tie entry at the smaller id");
  check(s.failures.empty(), "a tie is unsupported, not a capture failure");
}

void test_tie_non_drawing_never_ties() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);  // 1: no commands, no children
  m.canvas_item_create(101, 1);  // 2: no commands, no children
  m.set_parent(100, kRootCanvas, 1);
  m.set_parent(101, kRootCanvas, 1);
  check(ties(m.snapshot(1, 1).state).empty(), "two non-drawing siblings never tie");
  m.add_rect(101, kRect, kRed, false, 2);
  check(ties(m.snapshot(2, 2).state).empty(), "one drawing and one non-drawing sibling do not tie");
  // A cleared item stops drawing.
  m.canvas_item_create(102, 3);  // 3
  m.set_parent(102, kRootCanvas, 3);
  m.add_rect(102, kRect, kGreen, false, 3);
  check(ties(m.snapshot(3, 3).state) == std::vector<Entry>{tie(2)}, "two drawing siblings tie");
  m.clear(102, 4);
  check(ties(m.snapshot(4, 4).state).empty(), "clear empties the commands: no longer drawing");
}

void test_tie_children_only_counts_as_drawing() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);  // 1: non-drawing sibling
  m.canvas_item_create(101, 1);  // 2: children only
  m.canvas_item_create(102, 1);  // 3: commands
  m.canvas_item_create(103, 1);  // 4: child of 2, no commands
  m.set_parent(100, kRootCanvas, 1);
  m.set_parent(101, kRootCanvas, 1);
  m.set_parent(102, kRootCanvas, 1);
  m.set_parent(103, 101, 1);
  m.add_rect(102, kRect, kRed, false, 1);
  const Snapshot s = m.snapshot(1, 1).state;
  check(ties(s) == std::vector<Entry>{tie(2)},
        "an item with only children is drawing; the entry names the smallest drawing id");
}

void test_tie_three_way() {
  Mirror m;
  bind_root(&m);
  drawing_siblings(&m, 3);
  check(ties(m.snapshot(1, 1).state) == std::vector<Entry>{tie(1)}, "a three-way tie is one entry");
  m.set_draw_index(100, 5, 2);
  check(ties(m.snapshot(2, 2).state) == std::vector<Entry>{tie(2)},
        "moving the smallest out leaves a tie named by the next smallest");
}

void test_tie_under_item_children() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);  // 1: P
  m.canvas_item_create(101, 1);  // 2: C1
  m.canvas_item_create(102, 1);  // 3: C2
  m.set_parent(100, kRootCanvas, 1);
  m.set_parent(102, 100, 1);
  m.set_parent(101, 100, 1);
  m.add_rect(101, kRect, kRed, false, 1);
  m.add_rect(102, kRect, kGreen, false, 1);
  Snapshot s = m.snapshot(1, 1).state;
  check(ties(s) == std::vector<Entry>{tie(2)},
        "two drawing children of an item tie; the entry names the smaller id");
  m.set_draw_index(101, 1, 2);
  m.set_draw_index(102, 0, 2);
  s = m.snapshot(2, 2).state;
  check(ties(s).empty(), "distinct indices under an item: no tie");
}

void test_tie_resolved_by_set_draw_index() {
  Mirror m;
  bind_root(&m);
  drawing_siblings(&m, 2);
  check(ties(m.snapshot(1, 1).state).size() == 1, "tied first");
  m.set_draw_index(101, 1, 2);
  const Snapshot s = m.snapshot(2, 2).state;
  check(ties(s).empty() && s.unsupported.empty(), "set_draw_index resolving the tie removes it");
}

void test_tie_ordering_with_unsupported_op() {
  Mirror m;
  bind_root(&m);
  drawing_siblings(&m, 2);
  m.add_unsupported(100, "canvas_item_add_circle", 1);
  m.set_material(101, 0x77, 1);
  m.viewport_attach_canvas(0x9999, kRootCanvas, 1);  // a session-level entry
  const Snapshot s = m.snapshot(1, 1).state;
  check(!s.unsupported.empty() && !s.unsupported[0].has_item,
        "session-level entries come before item-level ones");
  const std::vector<Entry> expected = {
      {1, "canvas_item_add_circle", UnsupportedReason::UnsupportedOp},
      tie(1),
      {2, "canvas_item_set_material", UnsupportedReason::UnknownMaterial},
  };
  check(item_entries(s) == expected,
        "item-level entries by item id, then op byte order "
        "(canvas_item_add_circle < canvas_item_set_draw_index)");
}

// G1a runtime case: a node entering the tree is appended at the RS default
// draw index 0 before the deferred _top_level_raise_self gives every
// top-level item a fresh index.
void test_tie_new_top_level_item_until_raise() {
  Mirror m;
  bind_root(&m);
  drawing_siblings(&m, 2);
  m.set_draw_index(100, 0, 1);
  m.set_draw_index(101, 1, 1);
  check(ties(m.snapshot(1, 1).state).empty(), "raised siblings do not tie");
  m.canvas_item_create(102, 2);  // 3
  m.set_parent(102, kRootCanvas, 2);
  m.add_rect(102, kRect, kGreen, false, 2);
  check(ties(m.snapshot(2, 2).state) == std::vector<Entry>{tie(1)},
        "a new top-level item at default index 0 ties with the existing index-0 sibling");
  m.set_draw_index(100, 2, 3);
  m.set_draw_index(101, 3, 3);
  m.set_draw_index(102, 4, 3);
  check(ties(m.snapshot(3, 3).state).empty(), "the tie is gone after the raise");
}

void test_degenerate_host_size_first() {
  Mirror m;
  bind_root(&m);
  m.viewport_attach_canvas(0x9999, kRootCanvas, 1);  // observed first
  m.set_degenerate_host_size(true);
  drawing_siblings(&m, 2);  // and a tie
  Snapshot s = m.snapshot(1, 1).state;
  check(s.unsupported.size() == 3, "degenerate, non-root-viewport, tie");
  if (s.unsupported.size() == 3) {
    check(!s.unsupported[0].has_item && s.unsupported[0].op == "root_viewport_size" &&
              s.unsupported[0].reason == UnsupportedReason::DegenerateHostSize,
          "degenerate-host-size is the first entry even when observed after another");
    check(std::string(grc::rs2::to_wire(s.unsupported[0].reason)) == "degenerate-host-size",
          "wire spelling degenerate-host-size");
    check(s.unsupported[1].reason == UnsupportedReason::NonRootViewport,
          "then the other session-level entries");
    check(s.unsupported[2].reason == UnsupportedReason::DrawIndexTie, "then item-level entries");
  }
  check(s.failures.empty(), "degenerate-host-size is unsupported, not a failure");
  m.set_draw_index(100, 9, 2);
  s = m.snapshot(2, 50).state;
  check(s.unsupported.size() == 2 && s.unsupported[0].op == "root_viewport_size",
        "present in every later snapshot");
  m.set_degenerate_host_size(false);
  check(m.snapshot(3, 51).state.unsupported.size() == 1, "off removes it");
  m.set_degenerate_host_size(true);
  s = m.snapshot(4, 52).state;
  check(s.unsupported.size() == 2 &&
            s.unsupported[0].reason == UnsupportedReason::DegenerateHostSize,
        "a later change can restore degenerate-host-size as the first entry");
  m.reset();
  check(m.snapshot(5, 53).state.unsupported.empty(), "reset() clears it");
}

void test_root_size_enforce_failed() {
  Mirror m;
  bind_root(&m);
  m.fail_root_size_enforce("degenerate-visible: window 64x64, visible 64x64, logical 640x360");
  m.fail_root_size_enforce("again");
  m.canvas_item_create(100, 2);
  Snapshot s = m.snapshot(1, 2).state;
  check(s.failures.size() == 1 && s.failures[0].reason == FailureReason::RootSizeEnforceFailed &&
            s.failures[0].detail ==
                "degenerate-visible: window 64x64, visible 64x64, logical 640x360",
        "root-size-enforce-failed is sticky and keeps the first detail");
  check(std::string(grc::rs2::to_wire(s.failures[0].reason)) == "root-size-enforce-failed",
        "wire spelling root-size-enforce-failed");
  check(s.status() == grc::rs2::TransactionStatus::CaptureFailure, "status capture-failure");
  m.fail_root_query("Viewport.get_world_2d");
  s = m.snapshot(2, 3).state;
  check(s.failures.size() == 2 && has_failure(s, FailureReason::RootQueryFailed),
        "it is a reason of its own, not a root-query-failed detail");
  m.reset();
  check(m.snapshot(3, 4).state.failures.empty(), "reset() clears it");
}

void test_omit_op_free() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);  // 1: A, on canvas 1
  m.canvas_item_create(101, 1);  // 2: B, child of A
  m.canvas_item_create(102, 1);  // 3: C, on canvas 1
  m.set_parent(100, kRootCanvas, 1);
  m.set_parent(101, 100, 1);
  m.set_parent(102, kRootCanvas, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  m.set_omit_op("free", 10);

  m.free_rid(102, 9);  // F-1: applies
  Snapshot s = m.snapshot(1, 9).state;
  check(item(s, 3) == nullptr && canvas(s, 1)->items == ids({1}), "a free at F-1 applies");

  m.free_rid(100, 10);  // F: dropped
  s = m.snapshot(2, 10).state;
  check(item(s, 1) != nullptr && item(s, 1)->parent.kind == ParentKind::Canvas &&
            item(s, 1)->parent.id == 1 && canvas(s, 1)->items == ids({1}),
        "omit-op free at F keeps the item and its parent link");
  check(item(s, 1)->children == ids({2}) && item(s, 2)->parent.kind == ParentKind::Item,
        "its child is not orphaned");
  check(item(s, 1)->commands.size() == 1, "it keeps its commands");

  m.free_rid(101, 11);  // later frame: dropped
  s = m.snapshot(3, 11).state;
  check(item(s, 2) != nullptr && item(s, 2)->parent.kind == ParentKind::Item &&
            item(s, 2)->parent.id == 1,
        "omit-op free at a later frame keeps the child and its parent link");
  check(m.stats().dropped_omit_op == 2, "two frees counted as dropped_omit_op");
  check(m.stats().free_unknown == 0, "a dropped free is not an unknown free");

  // The RID is still known: a later call on it is no pre-existing-object.
  m.set_visible(100, false, 12);
  s = m.snapshot(4, 12).state;
  check(s.failures.empty() && !item(s, 1)->visible, "the kept item still takes updates");

  m.set_omit_op("", 0);
  m.free_rid(100, 13);
  check(item(m.snapshot(5, 13).state, 1) == nullptr, "an empty op disables omit-op");
}

void test_omit_op_visible_only() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_omit_op("canvas_item_set_visible", 6);
  m.set_visible(100, false, 5);  // before F: applies
  Snapshot s = m.snapshot(1, 5).state;
  check(!item(s, 1)->visible, "set_visible before F applies");
  m.set_visible(100, true, 6);  // F: dropped
  m.set_modulate(100, kRed, 6);
  m.set_self_modulate(100, kGreen, 6);
  m.set_z_index(100, 2, 6);
  m.add_rect(100, kRect, kRed, false, 6);
  m.set_visible(100, true, 7);  // later: dropped
  m.free_rid(100, 8);           // not the omitted op: applies
  s = m.snapshot(2, 7).state;
  check(item(s, 1) == nullptr, "free is not the omitted op");
  check(m.stats().dropped_omit_op == 2, "only the two set_visible calls were dropped");

  Mirror n;
  bind_root(&n);
  n.canvas_item_create(100, 1);
  n.set_omit_op("canvas_item_set_visible", 6);
  n.set_visible(100, false, 6);
  n.set_modulate(100, kRed, 6);
  n.add_rect(100, kRect, kRed, false, 6);
  s = n.snapshot(1, 6).state;
  check(item(s, 1)->visible && item(s, 1)->modulate == kRed && item(s, 1)->commands.size() == 1,
        "omit-op canvas_item_set_visible drops only that op");
  check(n.stats().dropped_omit_update == 0, "omit-op is not counted as omit-update");
}

void test_omit_op_identity_creates() {
  Mirror m;
  bind_root(&m);
  m.set_omit_op("canvas_item_create", 3);
  m.canvas_item_create(100, 2);  // applies
  m.canvas_item_create(101, 3);  // dropped
  m.set_parent(101, kRootCanvas, 3);
  Snapshot s = m.snapshot(1, 3).state;
  check(s.items.size() == 1 && item(s, 1) != nullptr, "canvas_item_create at F is dropped");
  check(has_failure(s, FailureReason::PreExistingObject),
        "the dropped item is unknown to later calls (identity ops are not exempt)");

  Mirror n;
  bind_root(&n);
  n.set_omit_op("canvas_create", 1);
  n.canvas_create(200, 1);
  check(n.snapshot(1, 1).state.canvases.size() == 1 && n.stats().dropped_omit_op == 1,
        "omit-op canvas_create drops the create");
  n.set_omit_op("viewport_set_canvas_transform", 1);
  n.viewport_set_canvas_transform(kRootViewport, kRootCanvas, {2, 0, 0, 2, 0, 0}, 1);
  check(canvas(n.snapshot(2, 1).state, 1)->xform == kRootXform, "omit-op on a viewport op");
  n.set_omit_op("canvas_item_add_circle", 1);
  n.canvas_item_create(100, 1);
  n.add_unsupported(100, "canvas_item_add_circle", 1);
  n.add_unsupported(100, "canvas_item_add_line", 1);
  s = n.snapshot(3, 1).state;
  check(item(s, 1)->commands.size() == 1 && item(s, 1)->commands[0].name == "canvas_item_add_line",
        "an unsupported add op is omitted by its own name");
}

void test_epoch() {
  Mirror m;
  bind_root(&m);
  m.set_drop_frame(5);
  m.set_omit_op("canvas_item_set_clip", 1);
  uint64_t e = m.epoch();
  m.canvas_item_create(100, 1);
  check(m.epoch() == e + 1, "an applied create advances the epoch");
  e = m.epoch();
  m.set_transform(100, {1, 0, 0, 1, 3, 4}, 2);
  check(m.epoch() == e + 1, "an applied setter advances the epoch");
  e = m.epoch();
  m.set_transform(100, {1, 0, 0, 1, 5, 6}, 5);
  check(m.epoch() == e, "a tap dropped by omit-update does not");
  m.set_clip(100, true, 2);
  check(m.epoch() == e, "a tap dropped by omit-op does not");
  m.free_rid(0x5151, 2);
  check(m.epoch() == e, "a free of an untracked RID (texture, mesh) does not");
  (void)m.snapshot(1, 2).state;
  (void)m.stats();
  check(m.epoch() == e, "reading does not");
  m.add_rect(100, kRect, kRed, false, 3);
  m.set_visible(100, false, 3);
  check(m.epoch() == e + 2, "every applied tap counts");
  e = m.epoch();
  m.set_visible(0x7777, false, 3);  // unknown RID: a failure is recorded
  check(m.epoch() == e + 1, "an applied tap on an unknown RID counts (the failure changed)");
  e = m.epoch();
  m.free_rid(100, 4);
  check(m.epoch() == e + 1, "a free of a tracked item counts");
  e = m.epoch();
  m.set_degenerate_host_size(true);
  check(m.epoch() == e + 1, "session-level setters count");
  e = m.epoch();
  m.reset();
  check(m.epoch() > e, "reset() never takes the epoch back");
}

void test_process_wide_g1b2() {
  using namespace grc::rs;
  mirror_enable(true);
  mirror_set_root(kRootViewport, kRootCanvas, kRootXform);
  const uint64_t e = mirror_epoch();
  mirror_instance().canvas_item_create(100, 1);
  check(mirror_epoch() == e + 1, "mirror_epoch");
  mirror_set_degenerate_host_size(true);
  mirror_fail_root_size_enforce("enforce");
  mirror_set_omit_op("canvas_item_set_z_index", 2);
  mirror_instance().set_z_index(100, 3, 2);
  Snapshot s = mirror_snapshot(1, 2).state;
  check(!s.unsupported.empty() && s.unsupported[0].op == "root_viewport_size",
        "mirror_set_degenerate_host_size");
  check(has_failure(s, FailureReason::RootSizeEnforceFailed), "mirror_fail_root_size_enforce");
  check(s.items.size() == 1 && s.items[0].z_index == 0 && mirror_stats().dropped_omit_op == 1,
        "mirror_set_omit_op");
  mirror_enable(false);
}

// --- textures (gate 2) ----------------------------

grc::rs::PayloadCopy rgba8_copy(int64_t w, int64_t h, const std::vector<uint8_t> &data,
                                grc::rs::PayloadPtr *bytes) {
  grc::rs::PayloadCopy copy;
  copy.status = "ok";
  copy.format = 5;  // RGBA8
  copy.width = w;
  copy.height = h;
  copy.mipmaps_known = true;
  copy.mipmaps = false;
  copy.data_bytes = static_cast<int64_t>(data.size());
  auto payload = std::make_shared<grc::rs::PayloadBytes>(
      grc::rs::encode_payload(5, w, h, false, data.data(), data.size()));
  copy.payload_bytes = static_cast<int64_t>(payload->size());
  copy.hash = grc::sha256_hex(payload->data(), payload->size());
  *bytes = payload;
  return copy;
}

std::vector<uint8_t> fill(int64_t w, int64_t h, uint8_t value) {
  return std::vector<uint8_t>(static_cast<std::size_t>(w * h * 4), value);
}

const grc::rs2::TextureEntry *texture(const Snapshot &s, uint32_t id) {
  for (const auto &t : s.textures) {
    if (t.id == id) return &t;
  }
  return nullptr;
}

// One item on the root canvas drawing `tex` with add_texture_rect (its own draw index, so
// sibling drawers never tie).
void drawing_item(Mirror *m, uint64_t item_rid, uint64_t tex_rid, uint64_t frame) {
  m->canvas_item_create(item_rid, frame);
  m->set_parent(item_rid, kRootCanvas, frame);
  m->set_draw_index(item_rid, static_cast<int32_t>(item_rid), frame);
  m->add_texture_rect(item_rid, kRect, tex_rid, false, kRed, false, frame);
}

// canvas2d (render-stream.md "Canvas texture maps"): maps by RID, resolved by each snapshot, and the
// shading numbers. Ids: placeholders 200 -> 1 and 201 -> 2, canvas textures 300 -> 3 and 301 -> 4.
void test_canvas2d_maps() {
  using grc::rs2::TextureEntry;
  using grc::rs2::TextureStatus;
  using grc::rs2::Transaction;
  using grc::rs2::make_patch;
  const std::array<float, 4> white = {1.0f, 1.0f, 1.0f, 1.0f};
  const auto missing = [](const Snapshot &s) {
    int count = 0;
    for (const auto &entry : s.unsupported) {
      if (entry.reason == UnsupportedReason::CanvasTextureChannel) {
        check(!entry.has_item && entry.op == "canvas_texture_set_channel",
              "the missing-map entry is session-level and names the channel setter");
        ++count;
      }
    }
    return count;
  };

  Mirror m;
  m.set_canvas2d(true);
  bind_root(&m);
  m.texture_2d_placeholder_create(200, 1);
  m.texture_2d_placeholder_create(201, 1);
  m.canvas_texture_create(300, 1);
  m.canvas_texture_create(301, 1);
  m.canvas_texture_set_channel(300, 0, 200, 1);
  drawing_item(&m, 100, 300, 1);
  Snapshot base = m.snapshot(1, 1).state;
  const TextureEntry *t = texture(base, 3);
  check(t != nullptr && t->canvas.has_maps && t->canvas.normal == 0 && t->canvas.specular == 0 &&
            t->canvas.shading == white && missing(base) == 0,
        "a new canvas texture carries no map and Godot's default shading");

  // One change at a time: a patch of that canvas texture alone, one version on.
  const auto step = [&](const std::string &label, uint32_t normal, uint32_t specular,
                        const std::array<float, 4> &shading, int entries) {
    const Snapshot next = m.snapshot(base.seq + 1, base.frame + 1).state;
    const Transaction patch = make_patch(base, next);
    const TextureEntry *was = texture(base, 3);
    const TextureEntry *now = texture(next, 3);
    check(was && now && patch.textures.size() == 1 && patch.textures[0].id == 3 &&
              patch.items.empty() && now->version == was->version + 1,
          label + ": a patch of the canvas texture alone, version + 1");
    check(now && now->status == TextureStatus::Ok && !now->has_reason &&
              now->canvas.normal == normal && now->canvas.specular == specular &&
              now->canvas.shading == shading,
          label + ": the entry");
    check(missing(next) == entries, label + ": the session entries");
    base = next;
  };
  m.canvas_texture_set_shading(300, {1.0f, 1.0f, 1.0f, 1.0f}, 0.25f, 2);
  step("shininess only", 0, 0, {1.0f, 1.0f, 1.0f, 0.25f}, 0);
  m.canvas_texture_set_shading(300, {0.5f, 0.25f, 0.0f, 0.125f}, 0.25f, 3);
  step("colour only", 0, 0, {0.5f, 0.25f, 0.0f, 0.25f}, 0);
  const std::array<float, 4> shaded = {0.5f, 0.25f, 0.0f, 0.25f};
  m.canvas_texture_set_channel(300, 1, 200, 4);
  step("normal map only", 1, 0, shaded, 0);
  m.canvas_texture_set_channel(300, 2, 201, 5);
  step("specular map only", 1, 2, shaded, 0);
  m.canvas_texture_set_channel(300, 1, 201, 6);
  step("another normal map", 2, 2, shaded, 0);

  // Calls that change nothing, the alpha included: no patch entry.
  m.canvas_texture_set_shading(300, {0.5f, 0.25f, 0.0f, 0.75f}, 0.25f, 7);
  m.canvas_texture_set_channel(300, 1, 201, 7);
  Snapshot still = m.snapshot(base.seq + 1, base.frame + 1).state;
  check(make_patch(base, still).textures.empty(), "a call that changes no number moves nothing");
  base = still;

  const float nan = std::numeric_limits<float>::quiet_NaN();
  const float inf = std::numeric_limits<float>::infinity();
  m.canvas_texture_set_shading(300, {nan, 0.25f, -inf, 1.0f}, inf, 8);
  step("not finite", 2, 2, {0.0f, 0.25f, 0.0f, 0.0f}, 0);

  // A freed map falls back to the engine's default: null, and nothing is missing. Its texture
  // entry leaves the table with it, so the patch also removes it.
  m.free_rid(201, 9);
  {
    const Snapshot next = m.snapshot(base.seq + 1, base.frame + 1).state;
    const Transaction patch = make_patch(base, next);
    const TextureEntry *now = texture(next, 3);
    check(now && now->canvas.normal == 0 && now->canvas.specular == 0 &&
              now->version == texture(base, 3)->version + 1 && missing(next) == 0 &&
              texture(next, 2) == nullptr && patch.removed_textures == std::vector<uint32_t>{2},
          "a freed map is null without a session entry");
    base = next;
  }

  // A RID that names no texture is a map that cannot be delivered; two of them give one entry.
  m.canvas_texture_set_channel(300, 1, 999, 10);
  m.canvas_texture_set_channel(301, 2, 998, 10);
  {
    const Snapshot next = m.snapshot(base.seq + 1, base.frame + 1).state;
    check(texture(next, 3)->canvas.normal == 0 && texture(next, 3)->status == TextureStatus::Ok &&
              missing(next) == 1,
          "unknown maps are null, the entries stay ok and one session entry says so");
    base = next;
  }
  // A canvas texture as a map: Godot finds no texture there and uses its default, so null says it
  // all and nothing is missing -- unlike the unknown RID it replaces.
  m.canvas_texture_set_channel(300, 1, 301, 11);
  m.canvas_texture_set_channel(301, 2, 0, 11);
  {
    const Snapshot next = m.snapshot(base.seq + 1, base.frame + 1).state;
    check(texture(next, 3)->canvas.normal == 0 && missing(next) == 0,
          "a map that is a canvas texture is null without a session entry");
    base = next;
  }
  m.free_rid(301, 12);
  {
    const Snapshot next = m.snapshot(base.seq + 1, base.frame + 1).state;
    check(texture(next, 3)->canvas.normal == 0 && missing(next) == 0,
          "freeing it leaves nothing missing");
    base = next;
  }

  // texture_replace frees its source: a map that named it falls back to the default.
  m.texture_2d_placeholder_create(210, 13);  // id 5
  m.texture_2d_placeholder_create(211, 13);  // id 6
  m.canvas_texture_set_channel(300, 1, 211, 13);
  base = m.snapshot(base.seq + 1, base.frame + 1).state;
  check(texture(base, 3)->canvas.normal == 6, "the map is delivered");
  m.texture_replace(210, 211, 14);
  {
    const Snapshot next = m.snapshot(base.seq + 1, base.frame + 1).state;
    check(texture(next, 3)->canvas.normal == 0 && missing(next) == 0,
          "the source of a texture_replace is freed");
  }

  // Adoption: maps and shading from the caller, version 1 also once its maps resolve.
  Mirror adopted;
  adopted.set_canvas2d(true);
  bind_root(&adopted);
  adopted.texture_2d_placeholder_create(200, 1);
  adopted.canvas_texture_adopt(300, 200, 200, 0, 0, 0, 1, {{0.5f, 0.5f, 0.5f, 1.0f}, 2.0f});
  const Snapshot a = adopted.snapshot(1, 1).state;
  const TextureEntry *entry = texture(a, 2);
  check(entry && entry->status == TextureStatus::Ok && entry->version == 1 &&
            entry->canvas.normal == 1 && entry->canvas.specular == 0 &&
            entry->canvas.shading == std::array<float, 4>{0.5f, 0.5f, 0.5f, 2.0f},
        "an adopted canvas texture carries its maps and shading at version 1");

  // A map still being copied is null with the session entry; it lands one version later.
  Mirror pending;
  pending.set_canvas2d(true);
  bind_root(&pending);
  pending.set_publish_pending(true);
  grc::rs::PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 9), &bytes);
  auto job = std::make_shared<grc::rs::TextureJob>(copy);
  pending.texture_2d_create(200, copy, nullptr, 1, job);
  pending.canvas_texture_create(300, 1);
  pending.canvas_texture_set_channel(300, 1, 200, 1);
  const Snapshot waiting = pending.snapshot(1, 1).state;
  check(texture(waiting, 1)->status == TextureStatus::Unsupported &&
            texture(waiting, 2)->canvas.normal == 0 && missing(waiting) == 1,
        "a pending map is null and reported");
  job->finish(copy, bytes);
  const Snapshot landed = pending.snapshot(2, 2).state;
  check(texture(landed, 2)->canvas.normal == 1 && missing(landed) == 0 &&
            texture(landed, 2)->version == texture(waiting, 2)->version + 1,
        "the landed map arrives one version on");

  // Without the switch the entry is the short one and the channel rules are unchanged.
  Mirror off;
  bind_root(&off);
  off.texture_2d_placeholder_create(200, 1);
  off.canvas_texture_create(300, 1);
  off.canvas_texture_set_channel(300, 0, 200, 1);
  const uint64_t epoch = off.epoch();
  off.canvas_texture_set_shading(300, {0.5f, 0.5f, 0.5f, 1.0f}, 0.25f, 1);
  check(off.epoch() == epoch, "shading is not recorded without canvas2d");
  off.canvas_texture_set_channel(300, 1, 200, 1);
  const Snapshot plain = off.snapshot(1, 1).state;
  check(!texture(plain, 2)->canvas.has_maps && texture(plain, 2)->status == TextureStatus::Unsupported &&
            texture(plain, 2)->reason == grc::rs2::TextureReason::CanvasTextureChannel &&
            missing(plain) == 0,
        "without canvas2d a normal map still makes the entry unsupported");
}

// the resource tables, the payload map and the name index are
// shared between snapshots and change by the entries that moved; the record plan over the
// differing entries equals records_before()'s full walk.
void test_hc4b_resource_tables() {
  Mirror m;
  bind_root(&m);
  m.set_inline_max(1u << 20);
  std::vector<grc::rs::PayloadPtr> bytes(130);
  for (uint64_t i = 0; i < 130; ++i) {
    // ids 1..130 in three chunks; ids 120 and 121 share their content (one hash, two entries).
    const auto copy = rgba8_copy(4, 4, fill(4, 4, static_cast<uint8_t>(i == 120 ? 119 : i)),
                                 &bytes[i]);
    m.texture_2d_create(600 + i, copy, bytes[i], 1);
    drawing_item(&m, 2000 + i, 600 + i, 1);
  }
  const grc::rs::Captured a = m.snapshot(1, 1);
  check(a.state.textures.size() == 130 && a.state.textures.chunks().size() == 3,
        "130 textures in 3 chunks of 64 ids");
  check(a.payloads.size() == 129 && a.names.size() == 129 && a.names_valid &&
            a.inline_count == 129,
        "one payload and one name per distinct hash; the inline count");
  const auto visited0 = m.stats().hc_resources_visited;
  const grc::rs::Captured b = m.snapshot(2, 2);
  check(b.state.textures.shares(a.state.textures) && b.payloads.same(a.payloads) &&
            b.names.same(a.names),
        "a static snapshot shares the texture table, the payload map and the name index");
  check(m.stats().hc_resources_visited == visited0, "a static snapshot visits no resource");
  grc::rs2::InlinePolicy policy;
  policy.inline_max_bytes = 1u << 20;
  check(grc::rs::plan_v11_records(&a, b, policy).records.empty() &&
            grc::rs::plan_v11_records(&a, b, policy).indexed,
        "a static plan is empty (indexed)");

  // One texture's new content: one entry of one chunk, one hash in, one out.
  grc::rs::PayloadPtr new_bytes;
  const auto changed = rgba8_copy(4, 4, fill(4, 4, 250), &new_bytes);
  m.texture_2d_update(600 + 70, changed, new_bytes, 0, 3);  // id 71: chunk 1
  const grc::rs::Captured c = m.snapshot(3, 3);
  check(c.state.textures.chunks()[0] == b.state.textures.chunks()[0] &&
            c.state.textures.chunks()[2] == b.state.textures.chunks()[2] &&
            c.state.textures.chunks()[1] != b.state.textures.chunks()[1],
        "a texture change replaces its own chunk only");
  check(c.payloads.count(changed.hash) == 1 && c.payloads.size() == 129 &&
            b.payloads.count(changed.hash) == 0,
        "the payload map swaps the one hash, the earlier map keeps its own");
  const auto plan = grc::rs::plan_v11_records(&b, c, policy);
  check(plan.indexed && plan.records.size() == 1 && plan.records[0].hash == changed.hash &&
            plan.inline_count == 129,
        "the plan names the one new hash");
  // A hash that leaves one entry but stays named by another (id 121 leaves id 120's content) is
  // not a record; one new hash named by two entries (ids 121 and 122) is one record.
  grc::rs::PayloadPtr other;
  const auto moved = rgba8_copy(4, 4, fill(4, 4, 251), &other);
  m.texture_2d_update(600 + 121, moved, other, 0, 4);  // id 122
  m.texture_2d_update(600 + 120, moved, other, 0, 4);  // id 121
  const grc::rs::Captured d = m.snapshot(4, 4);
  for (const grc::rs::Captured *base : {&a, &b, &c}) {
    const auto got = grc::rs::plan_v11_records(base, d, policy);
    const auto want = grc::rs2::records_before(&base->state, d.state, policy);
    bool same = got.indexed && got.records.size() == want.size() &&
                got.inline_count == grc::rs2::inline_names(d.state, policy).size();
    for (std::size_t k = 0; same && k < want.size(); ++k) {
      same = got.records[k].hash == want[k].hash;
    }
    check(same, "the indexed plan equals records_before() from an older base");
  }
  // A freed texture nothing names leaves the table, the map and the index.
  m.free_rid(2000 + 5, 5);
  m.free_rid(600 + 5, 5);
  const grc::rs::Captured e = m.snapshot(5, 5);
  check(texture(e.state, 6) == nullptr && e.payloads.count(a.state.textures[5].hash) == 0 &&
            e.names.find_entry(a.state.textures[5].hash) == nullptr,
        "a freed texture leaves the table, the payload map and the name index");
}

void test_hc4b_skip_dirty_texture() {
  // hc-skip-dirty-texture: the first published texture marked loses its marks; the oracle sees it.
  Mirror m;
  m.set_hc_shadow(true);
  m.set_hc_sabotage_texture(true);
  bind_root(&m);
  grc::rs::PayloadPtr a_bytes;
  m.texture_2d_create(500, rgba8_copy(4, 4, fill(4, 4, 1), &a_bytes), a_bytes, 1);
  drawing_item(&m, 100, 500, 1);
  m.snapshot(1, 1);
  grc::rs::PayloadPtr b_bytes;
  m.texture_2d_update(500, rgba8_copy(4, 4, fill(4, 4, 2), &b_bytes), b_bytes, 0, 2);
  m.snapshot(2, 2);
  check(m.stats().hc_dirty_marks_dropped_textures > 0 &&
            m.hc_shadow_failure().rfind("textures id 1", 0) == 0,
        "the shadow oracle catches hc-skip-dirty-texture (" + m.hc_shadow_failure() + ")");
  g_expected_shadow_mismatches += m.stats().hc_shadow_mismatches;
}

// render-stream.md "Textures and variants" and the hint watch (the `create` source).
void test_v15_size_override_and_hint_watch() {
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadPtr a;
  const auto a_copy = rgba8_copy(8, 4, fill(8, 4, 1), &a);
  m.texture_2d_create(500, a_copy, a, 1);
  drawing_item(&m, 100, 500, 1);
  m.texture_set_size_override(500, 8, 4, 1);  // the stored size: absent, no version
  Snapshot s = m.snapshot(1, 1).state;
  check(texture(s, 1)->size_override_w == 0 && texture(s, 1)->version == 1,
        "an override equal to the stored size is absent and keeps the version");
  m.texture_set_size_override(500, 6, 3, 2);
  s = m.snapshot(2, 2).state;
  check(texture(s, 1)->size_override_w == 6 && texture(s, 1)->size_override_h == 3 &&
            texture(s, 1)->version == 2,
        "a differing override is carried and moves the version (" +
            std::to_string(texture(s, 1)->size_override_w) + "x" +
            std::to_string(texture(s, 1)->size_override_h) + " v" +
            std::to_string(texture(s, 1)->version) + ")");
  m.texture_set_size_override(500, 6, 3, 3);
  m.texture_set_size_override(500, 0, 3, 3);      // GLES3 refuses: nothing
  m.texture_set_size_override(500, 16385, 3, 3);  // likewise
  s = m.snapshot(3, 3).state;
  check(texture(s, 1)->version == 2 && texture(s, 1)->size_override_w == 6,
        "a repeated or refused override changes nothing");
  grc::rs::PayloadPtr b;
  const auto b_copy = rgba8_copy(8, 4, fill(8, 4, 2), &b);
  m.texture_2d_update(500, b_copy, b, 0, 4);
  s = m.snapshot(4, 4).state;
  check(texture(s, 1)->size_override_w == 6 && texture(s, 1)->version == 3,
        "the override survives texture_2d_update");
  grc::rs::PayloadPtr c;
  const auto c_copy = rgba8_copy(8, 4, fill(8, 4, 3), &c);
  m.texture_2d_create(501, c_copy, c, 5);  // id 2
  m.texture_replace(500, 501, 5);
  s = m.snapshot(5, 5).state;
  check(texture(s, 1)->size_override_w == 0 && texture(s, 1)->version == 4,
        "texture_replace takes the source's override (none)");
  m.texture_set_size_override(500, 8, 4, 6);
  s = m.snapshot(6, 6).state;
  check(texture(s, 1)->version == 4, "the stored size after a replace is no change");

  // The hint watch: a create is handed over once, at rest, with the entry a snapshot carries.
  Mirror h;
  h.set_hint_watch(true);
  bind_root(&h);
  grc::rs::PayloadPtr d;
  const auto dc = rgba8_copy(4, 4, fill(4, 4, 7), &d);
  h.texture_2d_create(600, dc, d, 1);
  grc::rs::PayloadPtr e;
  const auto e_copy = rgba8_copy(4, 4, fill(4, 4, 8), &e);
  h.texture_2d_create(601, e_copy, e, 1);
  grc::rs::PayloadPtr f;
  const auto f_copy = rgba8_copy(4, 4, fill(4, 4, 9), &f);
  h.texture_2d_update(601, f_copy, f, 0, 1);  // changed: dropped
  std::vector<Mirror::HintSource> sources;
  h.poll_hint_sources(&sources);
  check(sources.size() == 1 && sources[0].rid == 600 && sources[0].entry.hash == dc.hash &&
            sources[0].body == d && sources[0].entry.payload_bytes == static_cast<uint64_t>(dc.payload_bytes),
        "the hint watch hands over the unchanged create once, with its own body");
  sources.clear();
  h.poll_hint_sources(&sources);
  check(sources.empty(), "a create is handed over only once");
  std::string hash;
  check(h.texture_hash(600, &hash) == 1 && hash == dc.hash, "texture_hash names the ok content");
  check(h.texture_hash(999, &hash) == 0, "texture_hash of an unknown RID is 0");
  h.free_rid(600, 2);
  check(h.texture_hash(600, &hash) == 0, "a freed texture's RID is unknown");
  std::vector<std::pair<std::string, grc::rs::PayloadPtr>> bodies;
  const grc::rs2::TextureEntry warm = Mirror::ok_image_entry(dc, &bodies);
  check(warm.has_hash && warm.hash == dc.hash && warm.width == 4 && warm.format == "RGBA8" &&
            bodies.empty(),
        "ok_image_entry carries the copy's shape (" + warm.format + ")");
}

grc::rs::MeshSurfaceInput mesh_input(float x0, uint32_t n);

// canvas2d: a flip-book's extra texture takes a wire id, so the textures created after it move up,
// and a canvas texture's maps move with them.
void test_flipbook_canvas_map_remap() {
  namespace books = grc::rs::flipbooks;
  Mirror m;
  m.set_canvas2d(3);
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.texture_2d_placeholder_create(200, 1);  // 1
  m.add_texture_rect(100, kRect, 200, false, kRed, false, 1);
  grc::rs::PayloadPtr body;
  const auto page = rgba8_copy(4, 4, fill(4, 4, 1), &body);
  books::Host host;
  host.grant(1);
  int texture_arg = 0;
  host.begin({1, 100, {}, 12, true, {{&texture_arg}}}, 1000,
      [&](std::uint64_t rid, books::Target &out) -> std::string {
        return m.flipbook_target(rid, &out) && out.item ? "" : "invalid-target";
      }, [](const books::FrameRequest &, books::Source &out) -> std::string {
        out = {900, {0, 0, 4, 4}, 4, 4, 900};  // a page the mirror does not know
        return {};
      }, [](const books::Source &) { return true; });
  bool page_alive = true;
  const auto publish = [&](std::uint64_t frame) {
    auto captured = m.snapshot(frame, frame);
    captured.flipbook_grant_epoch = host.grant_epoch();
    captured.flipbooks = host.sample(captured, frame * 2000,
        [&](std::uint64_t rid) { return m.flipbook_texture_id(rid); },
        [&](const books::Source &) {
          return books::ImageRead{Mirror::flipbook_image(page, body, 4, 4, 1, false), {}};
        }, [&](const books::Source &) { return page_alive; });
    return host.project(captured);
  };
  // A sampler global: its texture ID moves with the table's, in the flip-book view alone.
  const auto bind_global = [&](std::uint64_t rid) {
    grc::rs::GlobalValue value;
    value.kind = grc::rs::GlobalValue::Kind::Rid;
    value.rid = rid;
    m.global_shader_call({grc::rs::GlobalShaderCall::Remove, "map", 0, grc::rs::GlobalValue{}});
    m.global_shader_call({grc::rs::GlobalShaderCall::Add, "map",
                          static_cast<std::int32_t>(grc::rs::GlobalType::Sampler2d), value});
  };
  const auto global_tex = [](const std::shared_ptr<const std::vector<grc::rs2::Param>> &globals) {
    return globals && globals->size() == 1 && globals->front().has_tex ? globals->front().tex : 0;
  };
  bind_global(200);
  const auto first = publish(1);
  check(first && first->state.textures.size() == 2, "flip-book maps: the extra texture takes id 2");
  check(first && global_tex(first->state.globals) == 1 &&
            first->state.globals == first->flipbook_unprojected_state->globals,
        "flip-book maps: a global whose texture keeps its id keeps the shared table");

  m.texture_2d_placeholder_create(210, 2);  // mirror 2, wire 3
  m.canvas_texture_create(300, 2);          // mirror 3, wire 4
  m.canvas_texture_set_channel(300, 1, 210, 2);
  m.canvas_texture_set_channel(300, 2, 210, 2);
  m.canvas_item_create(101, 2);
  m.set_parent(101, kRootCanvas, 2);
  m.add_texture_rect(101, kRect, 300, false, kRed, false, 2);
  bind_global(210);
  m.canvas_light_create(400, 2);
  m.canvas_light_set_texture(400, 210, 2);
  m.canvas_light_attach_to_canvas(400, kRootCanvas, 2);
  const auto second = publish(2);
  const auto *canvas_texture = second ? second->state.textures.find(4) : nullptr;
  check(canvas_texture && canvas_texture->has_canvas && canvas_texture->canvas.normal == 3 &&
            canvas_texture->canvas.specular == 3,
        "flip-book maps: the maps carry the moved wire id");
  check(second && global_tex(second->state.globals) == 3,
        "flip-book maps: a global carries the moved wire id");
  check(second && global_tex(second->flipbook_unprojected_state->globals) == 2,
        "flip-book maps: the ordinary view's global keeps the mirror id");
  const auto light_texture = [](const grc::rs2::Snapshot &state) {
    return state.lights.size() == 1 ? state.lights.front().texture : 0;
  };
  check(second && light_texture(second->state) == 3 &&
            light_texture(*second->flipbook_unprojected_state) == 2,
        "flip-book maps: a point light carries the moved wire id, in the flip-book view alone");
  const auto third = publish(3);
  check(third && second && third->state.globals == second->state.globals,
        "flip-book maps: an unchanged global table is projected once, so a patch compares nothing");

  // The extra page leaves the table, but the IDs after it stay moved.
  page_alive = false;
  const auto fourth = publish(4);
  check(fourth && !fourth->state.textures.find(2) && light_texture(fourth->state) == 3 &&
            fourth->state.textures.find(3),
        "flip-book maps: a point light keeps the moved wire id after the extra page is gone");
}

void test_flipbook_supplemental_update() {
  namespace books = grc::rs::flipbooks;
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  Mirror::V11Options options;
  options.mesh_dynamic.mode = grc::rs2::MeshDynamicMode::All;
  options.mesh_dynamic.max_bytes = 1 << 20;
  m.set_v11(options);
  m.mesh_create(500, 1);
  m.mesh_add_surface(500, mesh_input(0, 3), 1);
  m.texture_2d_placeholder_create(200, 1);
  m.add_texture_rect(100, kRect, 200, false, kRed, false, 1);
  grc::rs::PayloadPtr original, updated;
  const auto a = rgba8_copy(4, 4, fill(4, 4, 1), &original);
  const auto b = rgba8_copy(4, 4, fill(4, 4, 2), &updated);
  books::Host host;
  host.grant(1);
  int reads = 0, texture = 0;
  host.begin({1, 100, {}, 12, true, {{&texture}}}, 1000,
      [&](std::uint64_t rid, books::Target &out) -> std::string {
        return m.flipbook_target(rid, &out) && out.item ? "" : "invalid-target";
      }, [](const books::FrameRequest &, books::Source &out) -> std::string {
        out = {201, {0, 0, 4, 4}, 4, 4, 201};
        return {};
      }, [](const books::Source &) { return true; });
  const auto publish = [&](std::uint64_t frame) {
    auto captured = m.snapshot(frame, frame);
    captured.flipbook_grant_epoch = host.grant_epoch();
    captured.flipbooks = host.sample(captured, frame * 2000,
        [&](std::uint64_t rid) { return m.flipbook_texture_id(rid); },
        [&](const books::Source &) {
          ++reads;
          return books::ImageRead{Mirror::flipbook_image(a, original, 4, 4, 1, false), {}};
        }, [](const books::Source &) { return true; });
    return host.project(captured);
  };
  const auto first = publish(1);
  check(first && first->flipbooks && first->flipbooks->live.size() == 1,
        "supplemental page is published before the mirror knows its RID");
  if (!first || !first->flipbooks || first->flipbooks->live.empty()) return;
  const std::string &mesh_hash = first->state.meshes.front().surfaces.front().hash;
  check(!first->names_valid && first->payloads.count(mesh_hash) == 1 &&
            first->serving_payloads().count(mesh_hash) == 0 &&
            first->serving_payloads().count(a.hash) == 1,
        "projected extra is servable with an invalid name index and inline mesh backing");
  const auto id = first->flipbooks->live.front().frames.front().texture;
  const auto *before = first->state.textures.find(id);
  check(before && before->hash == a.hash, "the first supplemental entry names its initial pixels");

  // The first update adopts a pre-arm texture with the update's pixels.
  m.texture_adopt(201, b, updated, grc::rs2::AdoptedContent::Current, 2);
  m.texture_2d_update(201, b, updated, 0, 2);
  const auto second = publish(2);
  const auto *after = second ? second->state.textures.find(id) : nullptr;
  check(before && after && after->version > before->version && after->hash == b.hash &&
            second->payloads.count(b.hash) && second->flipbooks->live.front().frames.front().texture == id &&
            reads == 1, "the ordinary update replaces supplemental pixels under the announced ID");
  const auto third = publish(3);
  const auto *stable = third ? third->state.textures.find(id) : nullptr;
  check(after && stable && stable->version == after->version && reads == 1,
        "an unchanged adopted image does not gain another version or read");
}

void test_texture_ids_versions_and_payloads() {
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadPtr a_bytes;
  const auto a0 = rgba8_copy(4, 4, fill(4, 4, 10), &a_bytes);
  m.texture_2d_create(500, a0, a_bytes, 1);           // id 1
  m.texture_2d_placeholder_create(501, 1);              // id 2
  grc::rs::PayloadPtr twin_bytes;
  const auto twin = rgba8_copy(4, 4, fill(4, 4, 10), &twin_bytes);
  m.texture_2d_create(502, twin, twin_bytes, 1);        // id 3, same hash as id 1
  drawing_item(&m, 100, 500, 1);
  m.add_texture_rect_region(100, kRect, 502, kRect, kGreen, true, true, 1);
  m.add_texture_rect(100, kRect, 0, true, kRed, false, 1);  // RID() -> tex null
  grc::rs::Captured c = m.snapshot(1, 1);
  const Snapshot &s = c.state;
  check(s.textures.size() == 3 && s.textures[0].id == 1 && s.textures[1].id == 2 &&
            s.textures[2].id == 3,
        "texture ids from one counter, every kind, sorted by id");
  check(texture(s, 1)->kind == grc::rs2::TextureKind::Image &&
            texture(s, 1)->status == grc::rs2::TextureStatus::Ok && texture(s, 1)->version == 1 &&
            texture(s, 1)->has_hash && texture(s, 1)->hash == a0.hash &&
            texture(s, 1)->format == "RGBA8" && texture(s, 1)->width == 4 &&
            texture(s, 1)->payload_bytes == static_cast<uint64_t>(a0.payload_bytes),
        "an ok image entry carries its hash, shape and payload size");
  check(texture(s, 2)->kind == grc::rs2::TextureKind::Placeholder && !texture(s, 2)->has_hash &&
            !texture(s, 2)->has_format && texture(s, 2)->width == 0,
        "a placeholder entry has no shape");
  check(texture(s, 3)->hash == texture(s, 1)->hash && c.payloads.size() == 1 &&
            c.payloads.count(a0.hash) == 1 && c.payloads.at(a0.hash)->size() ==
                                                   static_cast<std::size_t>(a0.payload_bytes),
        "equal bytes share one hash and one payload, but keep two ids");
  const auto *i = item(s, 1);
  check(i != nullptr && i->commands.size() == 3 &&
            i->commands[0].kind == CommandKind::AddTextureRect && i->commands[0].has_tex &&
            i->commands[0].tex == 1 &&
            i->commands[1].kind == CommandKind::AddTextureRectRegion && i->commands[1].tex == 3 &&
            i->commands[1].transpose && i->commands[1].clip_uv &&
            i->commands[2].kind == CommandKind::AddTextureRect && !i->commands[2].has_tex &&
            i->commands[2].tile && i->content_version == grc::rs::command_list_digest(i->commands.vector()),
        "texture draws keep their raw arguments and name wire ids (RID() -> null)");
  check(item_entries(s).empty(), "no unsupported entry for supported textures");

  // An update with the same shape: version + 1, a new payload, the same id.
  grc::rs::PayloadPtr a1_bytes;
  const auto a1 = rgba8_copy(4, 4, fill(4, 4, 20), &a1_bytes);
  m.texture_2d_update(500, a1, a1_bytes, 0, 2);
  c = m.snapshot(2, 2);
  check(texture(c.state, 1)->version == 2 && texture(c.state, 1)->hash == a1.hash &&
            c.payloads.count(a1.hash) == 1 && c.payloads.count(a0.hash) == 1,
        "texture_2d_update: version + 1, new hash; the twin keeps the old payload alive");
  // A shape change through update is unsupported (update-shape-mismatch), a layer too.
  grc::rs::PayloadPtr big_bytes;
  const auto big = rgba8_copy(8, 8, fill(8, 8, 30), &big_bytes);
  m.texture_2d_update(502, big, big_bytes, 0, 3);
  m.texture_2d_update(500, a1, a1_bytes, 1, 3);
  c = m.snapshot(3, 3);
  check(texture(c.state, 3)->status == grc::rs2::TextureStatus::Unsupported &&
            texture(c.state, 3)->has_reason &&
            texture(c.state, 3)->reason == grc::rs2::TextureReason::UpdateShapeMismatch &&
            !texture(c.state, 3)->has_hash && texture(c.state, 3)->payload_bytes == 0 &&
            texture(c.state, 3)->version == 2,
        "an update with another shape: unsupported update-shape-mismatch, version + 1");
  check(texture(c.state, 1)->reason == grc::rs2::TextureReason::LayeredUpdate &&
            c.payloads.empty(),
        "a layered update: unsupported layered-update; no ok payload left");
  check(item_entries(c.state) ==
            std::vector<Entry>{{1, "canvas_item_add_texture_rect",
                                UnsupportedReason::UnsupportedTexture},
                               {1, "canvas_item_add_texture_rect_region",
                                UnsupportedReason::UnsupportedTexture}},
        "a draw naming an unsupported texture adds unsupported-texture per (op, reason)");
  // A placeholder has no shape to update: unsupported, and the entry says why, as receivers require.
  m.texture_2d_update(501, a1, a1_bytes, 0, 3);
  c = m.snapshot(4, 4);
  check(texture(c.state, 2)->kind == grc::rs2::TextureKind::Placeholder &&
            texture(c.state, 2)->status == grc::rs2::TextureStatus::Unsupported &&
            texture(c.state, 2)->has_reason &&
            texture(c.state, 2)->reason == grc::rs2::TextureReason::UpdateShapeMismatch,
        "an updated placeholder: unsupported update-shape-mismatch");
  // An update of a RID never seen created changes nothing.
  m.texture_2d_update(999, a1, a1_bytes, 0, 3);
  check(m.stats().texture_update_unknown == 1, "an unknown update is counted only");
}

void test_texture_replace_free_and_tombstones() {
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadPtr a_bytes;
  const auto a = rgba8_copy(4, 4, fill(4, 4, 1), &a_bytes);
  m.texture_2d_create(500, a, a_bytes, 1);   // id 1 (A)
  m.texture_2d_placeholder_create(501, 1);   // id 2 (P1)
  m.texture_2d_placeholder_create(502, 1);   // id 3 (P2)
  drawing_item(&m, 100, 500, 1);
  drawing_item(&m, 101, 501, 1);
  drawing_item(&m, 102, 502, 1);
  m.snapshot(1, 1);

  // set_image: create + replace in one frame. The temporary id never reaches a snapshot.
  grc::rs::PayloadPtr a2_bytes;
  const auto a2 = rgba8_copy(8, 8, fill(8, 8, 2), &a2_bytes);
  m.texture_2d_create(510, a2, a2_bytes, 2);  // id 4 (temporary)
  m.texture_replace(500, 510, 2);
  grc::rs::Captured c = m.snapshot(2, 2);
  check(texture(c.state, 1)->version == 2 && texture(c.state, 1)->hash == a2.hash &&
            texture(c.state, 1)->width == 8 && texture(c.state, 4) == nullptr,
        "texture_replace: t takes b's content at version + 1, b's id leaves the table");
  // The by-texture's RID is gone: a draw naming it is unknown-texture.
  m.add_texture_rect(100, kRect, 510, false, kRed, false, 2);
  c = m.snapshot(3, 3);
  const std::vector<Entry> unknown_texture_entries{
      {1, "canvas_item_add_texture_rect", UnsupportedReason::UnknownTexture}};
  check(item(c.state, 1)->commands.back().kind == CommandKind::Unsupported &&
            item(c.state, 1)->commands.back().unsupported_reason ==
                grc::rs2::UnsupportedCmdReason::UnknownTexture &&
            item_entries(c.state) == unknown_texture_entries,
        "a draw naming an unknown RID is an unsupported unknown-texture command");

  // Placeholder -> image through replace (kind change); P1 freed while still drawn.
  grc::rs::PayloadPtr e_bytes;
  const auto e = rgba8_copy(4, 4, fill(4, 4, 3), &e_bytes);
  m.texture_2d_create(520, e, e_bytes, 4);  // id 5
  m.texture_replace(502, 520, 4);
  m.free_rid(501, 4);
  c = m.snapshot(4, 4);
  check(texture(c.state, 3)->kind == grc::rs2::TextureKind::Image &&
            texture(c.state, 3)->version == 2 && texture(c.state, 3)->hash == e.hash &&
            texture(c.state, 5) == nullptr,
        "a placeholder becomes an image through replace (same id, kind change)");
  check(texture(c.state, 2) != nullptr &&
            texture(c.state, 2)->status == grc::rs2::TextureStatus::Freed &&
            texture(c.state, 2)->version == 1 && !texture(c.state, 2)->has_hash &&
            texture(c.state, 2)->kind == grc::rs2::TextureKind::Placeholder,
        "a freed texture a command still names is a freed tombstone, version unchanged");
  // The tombstone leaves the table at the first snapshot in which nothing names it.
  m.clear(101, 5);
  c = m.snapshot(5, 5);
  check(texture(c.state, 2) == nullptr, "an unreferenced tombstone leaves the table");
  // Free of an unreferenced texture: the id leaves at once.
  m.free_rid(500, 6);
  m.clear(100, 6);
  c = m.snapshot(6, 6);
  check(texture(c.state, 1) == nullptr && m.stats().free_unknown == 0,
        "free: a texture leaves the table; a texture free is not free_unknown");
  // A new texture gets an id above every earlier one.
  m.texture_2d_placeholder_create(530, 7);
  c = m.snapshot(7, 7);
  check(c.state.textures.back().id == 6, "ids are never reused");
}

void test_texture_unsupported_copies_and_filters() {
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadCopy refused;
  refused.status = "unsupported";
  refused.reason = "unsupported-format";
  refused.format = 11;  // RGBAF
  refused.width = 4;
  refused.height = 4;
  refused.mipmaps_known = true;
  m.texture_2d_create(500, refused, nullptr, 1);
  drawing_item(&m, 100, 500, 1);
  m.set_texture_filter(100, 2, 1);
  m.set_texture_repeat(100, 3, 1);
  m.set_texture_filter(100, 99, 1);  // out of range: ignored
  m.set_texture_defaults(grc::rs2::Filter::Nearest, grc::rs2::Repeat::Disabled);
  m.viewport_set_texture_filter(kRootViewport, 2, 2);
  m.viewport_set_texture_filter(kRootViewport, 0, 2);  // DEFAULT: refused by the server
  m.viewport_set_texture_repeat(0x9999, 2, 2);         // another viewport
  m.add_unsupported(100, "canvas_item_add_lcd_texture_rect_region", 2);
  const Snapshot s = m.snapshot(1, 2).state;
  const auto *t = texture(s, 1);
  check(t != nullptr && t->status == grc::rs2::TextureStatus::Unsupported &&
            t->reason == grc::rs2::TextureReason::UnsupportedFormat && t->format == "RGBAF" &&
            t->width == 4 && !t->has_hash && t->payload_bytes == 0,
        "an unsupported-format copy is an unsupported entry with its shape and no hash");
  check(item(s, 1)->texture_filter == grc::rs2::Filter::Linear &&
            item(s, 1)->texture_repeat == grc::rs2::Repeat::Mirror &&
            item(s, 1)->content_version ==
                grc::rs::command_list_digest(item(s, 1)->commands.vector()),
        "item filter/repeat are item fields, not content");
  check(s.default_texture_filter == grc::rs2::Filter::Linear &&
            s.default_texture_repeat == grc::rs2::Repeat::Disabled,
        "the root viewport default filter/repeat are transaction scalars");
  bool non_root = false;
  for (const auto &u : s.unsupported) {
    non_root = non_root || (!u.has_item && u.reason == UnsupportedReason::NonRootViewport &&
                            u.op == "viewport_set_default_canvas_item_texture_repeat");
  }
  check(non_root, "another viewport's default is the session-level non-root-viewport entry");
  check(item_entries(s) ==
            std::vector<Entry>{{1, "canvas_item_add_lcd_texture_rect_region",
                                UnsupportedReason::UnsupportedOp},
                               {1, "canvas_item_add_texture_rect",
                                UnsupportedReason::UnsupportedTexture}},
        "item-level entries ordered by op then reason");
}

// render-stream.md "Textures and variants" (kind canvas) and "Item-level unsupported entries" (the diffuse chain).
void test_canvas_texture() {
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadPtr a_bytes;
  const auto a = rgba8_copy(4, 4, fill(4, 4, 1), &a_bytes);
  m.texture_2d_create(500, a, a_bytes, 1);  // id 1 (A)
  m.canvas_texture_create(600, 1);          // id 2 (CT)
  drawing_item(&m, 100, 600, 1);             // names CT, not A, directly
  Snapshot s = m.snapshot(1, 1).state;
  const auto *ct = texture(s, 2);
  check(ct != nullptr && ct->kind == grc::rs2::TextureKind::Canvas &&
            ct->status == grc::rs2::TextureStatus::Ok && ct->version == 1 &&
            ct->has_canvas && !ct->canvas.has_diffuse &&
            ct->canvas.filter == grc::rs2::Filter::Default &&
            ct->canvas.repeat == grc::rs2::Repeat::Default,
        "canvas_texture_create: new id, kind canvas, {diffuse: null, filter/repeat: default}");
  check(item(s, 1)->commands.back().kind == CommandKind::AddTextureRect &&
            item(s, 1)->commands.back().has_tex && item(s, 1)->commands.back().tex == 2,
        "a draw naming a canvas texture resolves it exactly like an image");

  const uint64_t e1 = m.epoch();
  m.canvas_texture_set_channel(600, 0, 500, 2);  // DIFFUSE <- A
  m.canvas_texture_set_filter(600, 1, 2);        // NEAREST
  m.canvas_texture_set_repeat(600, 2, 2);        // ENABLED
  check(m.epoch() > e1, "canvas_texture_set_* bump the mutation epoch");
  s = m.snapshot(2, 2).state;
  ct = texture(s, 2);
  check(ct->version == 4 && ct->canvas.has_diffuse && ct->canvas.diffuse == 1 &&
            ct->canvas.filter == grc::rs2::Filter::Nearest &&
            ct->canvas.repeat == grc::rs2::Repeat::Enabled && ct->status == grc::rs2::TextureStatus::Ok,
        "diffuse, filter and repeat each bump version by one on an actual change");

  // Re-setting the same filter is not a change: no version bump.
  m.canvas_texture_set_filter(600, 1, 3);
  s = m.snapshot(3, 3).state;
  check(texture(s, 2)->version == 4, "setting the same filter again does not bump version");

  // A normal (or specular) channel set to a non-null texture makes the entry unsupported.
  m.canvas_texture_set_channel(600, 1, 999, 4);  // NORMAL <- some RID (its id is irrelevant)
  s = m.snapshot(4, 4).state;
  ct = texture(s, 2);
  check(ct->version == 5 && ct->status == grc::rs2::TextureStatus::Unsupported && ct->has_reason &&
            ct->reason == grc::rs2::TextureReason::CanvasTextureChannel && ct->has_canvas &&
            ct->canvas.has_diffuse,
        "a non-null normal channel: unsupported canvas-texture-channel, diffuse unchanged");
  check(item_entries(s) == std::vector<Entry>{{1, "canvas_item_add_texture_rect",
                                               UnsupportedReason::UnsupportedTexture}},
        "a draw naming the now-unsupported canvas texture gets the derived entry");

  // Clearing it back to null makes the entry ok again.
  m.canvas_texture_set_channel(600, 1, 0, 5);  // NORMAL <- null
  s = m.snapshot(5, 5).state;
  check(texture(s, 2)->status == grc::rs2::TextureStatus::Ok && texture(s, 2)->version == 6,
        "clearing the normal channel back to null makes the entry ok again");

  // A diffuse set to a RID the mirror never saw created: unsupported unknown-texture, diffuse null.
  m.canvas_texture_set_channel(600, 0, 777, 6);
  s = m.snapshot(6, 6).state;
  ct = texture(s, 2);
  check(ct->status == grc::rs2::TextureStatus::Unsupported &&
            ct->reason == grc::rs2::TextureReason::UnknownTexture && !ct->canvas.has_diffuse,
        "an unresolvable diffuse RID: unsupported unknown-texture, diffuse null on the wire");

  // A freed image a canvas texture's diffuse still names is a tombstone (not just a command).
  m.canvas_texture_set_channel(600, 0, 500, 7);  // DIFFUSE <- A again
  m.free_rid(500, 7);
  s = m.snapshot(7, 7).state;
  check(texture(s, 1) != nullptr && texture(s, 1)->status == grc::rs2::TextureStatus::Freed,
        "a canvas texture's diffuse keeps a freed image alive as a tombstone");

  // omit-op on canvas_texture_set_texture_filter drops only that call.
  m.set_omit_op("canvas_texture_set_texture_filter", 8);
  const uint64_t before = texture(m.snapshot(8, 8).state, 2)->version;
  m.canvas_texture_set_filter(600, 2, 8);  // would change nearest -> linear if applied
  s = m.snapshot(9, 8).state;
  check(texture(s, 2)->version == before && texture(s, 2)->canvas.filter == grc::rs2::Filter::Nearest,
        "omit-op canvas_texture_set_texture_filter drops the call");
}

// render-stream.md "Textures and variants" field table and "Item-level unsupported entries": a freed canvas
// entry carries `canvas: null`, so its tombstone names no diffuse. A draw naming it adds no derived
// unsupported-texture (the validator reads only the wire), and its old diffuse is no longer kept
// as a tombstone by it ("a tombstone leaves the table once nothing names it").
void test_freed_canvas_texture_diffuse() {
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadCopy refused;
  refused.status = "unsupported";
  refused.reason = "unsupported-format";
  refused.format = 11;  // RGBAF
  refused.width = 4;
  refused.height = 4;
  refused.mipmaps_known = true;
  m.texture_2d_create(500, refused, nullptr, 1);  // id 1 (U, unsupported)
  m.canvas_texture_create(600, 1);                // id 2 (CT)
  m.canvas_texture_set_channel(600, 0, 500, 1);   // DIFFUSE <- U
  drawing_item(&m, 100, 600, 1);                  // names CT
  Snapshot s = m.snapshot(1, 1).state;
  check(item_entries(s) == std::vector<Entry>{{1, "canvas_item_add_texture_rect",
                                               UnsupportedReason::UnsupportedTexture}},
        "a draw naming a canvas texture whose diffuse is unsupported gets the derived entry");

  m.free_rid(600, 2);  // CT freed while the draw still names it
  s = m.snapshot(2, 2).state;
  const auto *ct = texture(s, 2);
  check(ct != nullptr && ct->status == grc::rs2::TextureStatus::Freed && !ct->has_canvas,
        "a freed canvas texture a draw still names is a tombstone with canvas null");
  check(item_entries(s).empty(),
        "a draw naming a freed canvas tombstone adds no derived entry (its diffuse is off the wire)");

  m.free_rid(500, 3);  // U freed: only the freed CT's old diffuse would still name it
  s = m.snapshot(3, 3).state;
  check(texture(s, 1) == nullptr,
        "a freed canvas tombstone keeps no diffuse tombstone (nothing on the wire names it)");
  check(texture(s, 2) != nullptr && texture(s, 2)->status == grc::rs2::TextureStatus::Freed,
        "the canvas tombstone itself stays while the draw names it");
}

// On a headless host the dummy storage returns RID()
// for every canvas_texture_create, so a CanvasTexture's draw names RID(). With the flag on, that
// draw is a typed refusal (canvas-texture-headless), never `tex: null` (the white default).
void test_canvas_texture_headless_refusal() {
  Mirror m;
  bind_root(&m);
  m.canvas_texture_create(0, 1);  // RID(): nothing registered
  drawing_item(&m, 100, 0, 1);
  Snapshot s = m.snapshot(1, 1).state;
  check(s.textures.empty() && item(s, 1)->commands.back().kind == CommandKind::AddTextureRect &&
            !item(s, 1)->commands.back().has_tex,
        "flag off: a draw naming RID() is tex null, and RID() registers no canvas texture");

  Mirror h;
  bind_root(&h);
  h.set_canvas_texture_headless(true);
  h.canvas_texture_create(0, 1);
  h.canvas_texture_set_filter(0, 1, 1);  // on RID(): ignored
  drawing_item(&h, 100, 0, 1);
  s = h.snapshot(1, 1).state;
  const auto &cmd = item(s, 1)->commands.back();
  check(s.textures.empty() && cmd.kind == CommandKind::Unsupported &&
            cmd.unsupported_reason == grc::rs2::UnsupportedCmdReason::CanvasTextureHeadless &&
            cmd.name == "canvas_item_add_texture_rect",
        "headless: a draw naming RID() is an unsupported canvas-texture-headless command");
  check(item_entries(s) == std::vector<Entry>{{1, "canvas_item_add_texture_rect",
                                               UnsupportedReason::CanvasTextureHeadless}},
        "headless: the refused draw gets its item-level entry");
  h.reset();
  drawing_item(&h, 100, 0, 1);
  check(!item(h.snapshot(1, 1).state, 1)->commands.back().has_tex &&
            item(h.snapshot(1, 1).state, 1)->commands.back().kind == CommandKind::AddTextureRect,
        "reset() clears the headless flag");
}

void test_texture_omit_op_and_spurious() {
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadPtr a_bytes;
  const auto a = rgba8_copy(4, 4, fill(4, 4, 1), &a_bytes);
  m.texture_2d_create(500, a, a_bytes, 1);
  drawing_item(&m, 100, 500, 1);
  m.set_omit_op("texture_2d_update", 5);
  check(!m.omits("texture_2d_update", 4) && m.omits("texture_2d_update", 5) &&
            !m.omits("texture_replace", 5),
        "omits() answers the omit-op rule");
  grc::rs::PayloadPtr a1_bytes;
  const auto a1 = rgba8_copy(4, 4, fill(4, 4, 2), &a1_bytes);
  const uint64_t e = m.epoch();
  m.texture_2d_update(500, a1, a1_bytes, 0, 5);
  Snapshot s = m.snapshot(1, 5).state;
  check(texture(s, 1)->version == 1 && texture(s, 1)->hash == a.hash && m.epoch() == e,
        "omit-op texture_2d_update drops the update");
  const uint64_t rid = m.spurious_texture_update(6);
  grc::rs::Captured c = m.snapshot(2, 6);
  check(rid == 500 && texture(c.state, 1)->version == 2 && texture(c.state, 1)->hash == a.hash &&
            c.payloads.at(a.hash)->size() == a_bytes->size() &&
            c.payloads.at(a.hash).get() != a_bytes.get(),
        "spurious-texture-update bumps the version and re-copies identical bytes");
}

// The engine's Item::clear() sets clip = false and keeps
// custom_rect (servers/rendering/renderer_canvas_render.h:455), so the mirror's clear does too.
void test_clear_resets_clip() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.set_custom_rect(100, true, {0, 0, 64, 48}, 1);
  m.set_clip(100, true, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  check(item(m.snapshot(1, 1).state, 1)->clip, "set_clip(true) stored");
  m.clear(100, 2);
  const Snapshot s = m.snapshot(2, 2).state;
  const auto *it = item(s, 1);
  check(!it->clip, "set_clip(true), clear: clip is false");
  check(it->custom_rect && it->custom_rect_rect == Rect4{0, 0, 64, 48},
        "clear keeps custom_rect and its rect");
  check(it->commands.empty() && it->content_version == grc::rs::command_list_digest({}),
        "clear publishes the empty command list and its digest");
}

void test_clear_then_reassert_clip() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.set_custom_rect(100, true, {0, 0, 64, 48}, 1);
  m.set_clip(100, true, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  const Snapshot base = m.snapshot(1, 1).state;
  // A Control redraw: clear, custom rect, clip, content, all in one frame.
  m.clear(100, 2);
  m.set_custom_rect(100, true, {0, 0, 64, 48}, 2);
  m.set_clip(100, true, 2);
  m.add_rect(100, kRect, kGreen, false, 2);
  const Snapshot cur = m.snapshot(2, 2).state;
  check(item(cur, 1)->clip, "set_clip(true), clear, set_clip(true): clip is true");
  const grc::rs2::Transaction patch = grc::rs2::make_patch(base, cur);
  bool found = false;
  for (const auto &e : patch.items) {
    if (e.state.id != 1) continue;
    found = true;
    check(e.state.clip == item(base, 1)->clip, "the patch entry's clip equals the base's");
    check(!e.commands_null, "the content change carries commands");
  }
  check(found, "the redrawn item is in the patch (content_version changed)");
  const Snapshot resolved = grc::rs2::resolve(base, patch);
  check(item(resolved, 1) != nullptr && item(resolved, 1)->clip,
        "the patch resolves to clip true: no clip change on the wire");
}

void test_omit_clip_then_clear() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  m.set_clip(100, true, 4);  // before the sabotage frame: applies
  check(item(m.snapshot(1, 4).state, 1)->clip, "a set_clip before the omit frame applies");
  m.set_omit_op("canvas_item_set_clip", 5);
  // Frame 5: the redraw's re-assertion is dropped, the clear still resets.
  m.clear(100, 5);
  m.set_clip(100, true, 5);
  m.add_rect(100, kRect, kGreen, false, 5);
  const Snapshot s = m.snapshot(2, 5).state;
  const auto *it = item(s, 1);
  check(!it->clip, "omit-op set_clip, then clear: clip false");
  check(it->commands.size() == 1 && it->commands[0].color == kGreen,
        "nothing of the dropped call applied; the content still changed");
  check(s.failures.empty(), "a dropped set_clip is no failure");
  check(m.stats().dropped_omit_op == 1, "one set_clip counted as dropped_omit_op");
}

// canvas_item_add_clip_ignore joins the generic
// add_unsupported path (`canvas_item_add_rect` neighbours like `canvas_item_add_circle` and
// `canvas_item_add_lcd_texture_rect_region` already exercise it), with reason unsupported-op and
// the `ignore` argument itself kept out of the wire entirely (it is counters.json's job, at the
// hook, not the mirror's).
void test_clip_ignore_tap() {
  // G5d: canvas_item_add_clip_ignore is the /4
  // add_clip_ignore command, the bool carried, in order; G3d's typed refusal is gone.
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.add_rect(100, kRect, kGreen, false, 1);
  m.add_clip_ignore(100, true, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  m.add_clip_ignore(100, false, 1);
  const Snapshot s = m.snapshot(1, 1).state;
  const auto *it = item(s, 1);
  check(it->commands.size() == 4 && it->commands[1].kind == CommandKind::AddClipIgnore &&
            it->commands[1].clip_ignore && it->commands[3].kind == CommandKind::AddClipIgnore &&
            !it->commands[3].clip_ignore,
        "add_clip_ignore keeps its place between the two add_rects, with its bool, both directions");
  check(it->content_version == grc::rs::command_list_digest(it->commands.vector()),
        "the digest includes clip-ignore commands");
  check(s.unsupported.empty(), "no item-level entry any more (D10: supported in /4)");

  m.set_omit_op("canvas_item_add_clip_ignore", 2);
  m.add_clip_ignore(100, true, 2);
  m.add_rect(100, kRect, kGreen, false, 2);
  const Snapshot s2 = m.snapshot(2, 2).state;
  check(item(s2, 1)->commands.size() == 5 &&
            item(s2, 1)->commands[4].kind == CommandKind::AddRect &&
            item(s2, 1)->content_version == grc::rs::command_list_digest(item(s2, 1)->commands.vector()),
        "omit-op leaves only the delivered commands in the list and digest");
  check(m.stats().dropped_omit_op == 1, "the drop is counted");

  m.set_omit_op("", 0);
  m.add_clip_ignore(999, true, 2);
  check(m.snapshot(2, 2).state.failures.size() == 1, "an unknown item fails like any other tap");
}

// G5d (render-stream.md "Draw commands"): every immediate geometry tap records
// the call, argument for argument and every array whole, in call order, and the snapshot is
// stamped V4 so make_full carries the /4 blocks.
void test_geometry_taps() {
  using grc::rs2::AxisStretchMode;
  using grc::rs2::Point2;
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadPtr bytes;
  const auto tex = rgba8_copy(4, 4, fill(4, 4, 7), &bytes);
  m.texture_2d_create(500, tex, bytes, 1);  // texture id 1
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.add_line(100, {8, 8.5f}, {136, 8.5f}, kRed, 1.0f, false, 1);
  m.add_polyline(100, {{8, 8}, {64, 8}, {64, 40}, {80, 40}}, {kRed, kGreen}, 4.0f, true, false, 1);
  m.add_polyline(100, {{0, 0}, {4, 0}, {8, 0}, {12, 0}}, {kGreen}, -1.0f, false, true, 1);
  m.add_circle(100, {32, 40}, 24.0f, kGreen, true, 1);
  m.add_primitive(100, {{8, 8}, {40, 8}, {8, 41}}, {kRed}, {}, 0, false, 1);
  m.add_primitive(100, {{0, 0}, {16, 0}, {16, 16}, {0, 16}}, {kGreen},
                  {{0, 0}, {1, 0}, {1, 1}, {0, 1}}, 500, true, 1);
  m.add_set_transform(100, {2, 0, 0, 2, 32, 0}, 1);
  m.add_triangle_array(100, {0, 1, 2, 0, 2, 3}, {{0, 0}, {8, 0}, {8, 8}, {0, 8}}, {kRed}, {}, false,
                       0, 1, 1);
  m.add_nine_patch(100, {8, 8, 56, 40}, {0, 0, 0, 0}, 500, {4, 4}, {4, 4}, 2, 1, false, kGreen, 1);
  m.add_set_transform(100, {1, 0, 0, 1, 0, 0}, 1);
  grc::rs::Captured c = m.snapshot(1, 1);
  const Snapshot &s = c.state;
  const auto *it = item(s, 1);
  check(it != nullptr && it->commands.size() == 10 && it->content_version ==
            grc::rs::command_list_digest(it->commands.vector()),
        "ten taps produce ten commands and a digest of that list");
  if (it == nullptr || it->commands.size() != 10) return;
  const auto &c0 = it->commands[0];
  check(c0.kind == CommandKind::AddLine && c0.line_from == Point2{8, 8.5f} &&
            c0.line_to == Point2{136, 8.5f} && c0.color == kRed && c0.width == 1.0f &&
            !c0.antialiased,
        "add_line: from, to, colour, width, aa as called");
  const auto &c1 = it->commands[1];
  check(c1.kind == CommandKind::AddPolyline && c1.points.size() == 4 && c1.colors.size() == 2 &&
            c1.width == 4.0f && c1.antialiased && c1.points[3] == Point2{80, 40},
        "add_polyline: every point and the hold-last colour list as given, never normalized");
  const auto &c2 = it->commands[2];
  check(c2.kind == CommandKind::AddMultiline && c2.points.size() == 4 && c2.colors.size() == 1 &&
            c2.width == -1.0f,
        "add_multiline: its own kind, width < 0 kept");
  const auto &c3 = it->commands[3];
  check(c3.kind == CommandKind::AddCircle && c3.circle_position == Point2{32, 40} &&
            c3.circle_radius == 24.0f && c3.antialiased,
        "add_circle: position, radius, colour, aa");
  const auto &c4 = it->commands[4];
  check(c4.kind == CommandKind::AddPrimitive && !c4.has_tex && c4.points.size() == 3 &&
            c4.uvs.empty(),
        "add_primitive with RID(): tex null (D11, no canvas texture this session)");
  const auto &c5 = it->commands[5];
  check(c5.kind == CommandKind::AddPolygon && c5.has_tex && c5.tex == 1 && c5.uvs.size() == 4,
        "add_polygon names its texture by wire id, UVs whole");
  check(it->commands[6].kind == CommandKind::AddSetTransform &&
            it->commands[6].transform == Xform{2, 0, 0, 2, 32, 0},
        "add_set_transform: the transform, in order (no mirror transform state)");
  const auto &c7 = it->commands[7];
  check(c7.kind == CommandKind::AddTriangleArray && c7.indices.size() == 6 &&
            c7.triangle_count == 1 && c7.points.size() == 4 && !c7.has_tex,
        "add_triangle_array: indices whole, count verbatim");
  const auto &c8 = it->commands[8];
  check(c8.kind == CommandKind::AddNinePatch && c8.tex == 1 && c8.x_axis == AxisStretchMode::TileFit &&
            c8.y_axis == AxisStretchMode::Tile && !c8.draw_center && c8.modulate == kGreen &&
            c8.np_margin_tl == Point2{4, 4} && c8.rect == Rect4{8, 8, 56, 40},
        "add_nine_patch: rect, source, margins, axis modes, draw_center, modulate");
  check(it->commands[9].transform == Xform{1, 0, 0, 1, 0, 0},
        "a reset to identity is its own command (replaced, not composed)");
  check(s.unsupported.empty(), "no item-level entry: every /4 op is a command");
  // The texture is named, so freeing it leaves a tombstone, as for the texture-rect ops.
  m.free_rid(500, 2);
  check(m.snapshot(2, 2).state.textures.size() == 1 &&
            m.snapshot(2, 2).state.textures[0].status == grc::rs2::TextureStatus::Freed,
        "a /4 op naming a freed texture keeps its tombstone");
  const grc::rs2::Transaction full = grc::rs2::make_full(s);

  // Skinned triangle arrays and out-of-range axis modes are typed refusals.
  Mirror k;
  bind_root(&k);
  k.canvas_item_create(100, 1);
  k.set_parent(100, kRootCanvas, 1);
  k.add_triangle_array(100, {}, {}, {}, {}, true, 0, -1, 1);
  k.add_nine_patch(100, kRect, kRect, 0, {1, 1}, {1, 1}, 3, 0, true, kRed, 1);
  const Snapshot ks = k.snapshot(1, 1).state;
  check(item(ks, 1)->commands[0].kind == CommandKind::Unsupported &&
            item(ks, 1)->commands[0].unsupported_reason ==
                grc::rs2::UnsupportedCmdReason::SkinnedGeometry,
        "bones or weights: unsupported skinned-geometry (D16)");
  check(item_entries(ks) ==
            std::vector<Entry>{
                {1, "canvas_item_add_nine_patch", UnsupportedReason::UnsupportedOp},
                {1, "canvas_item_add_triangle_array", UnsupportedReason::SkinnedGeometry}},
        "their item-level entries, sorted by op");
}

// D11: RID() is `tex: null` until a headless host has created a canvas texture; from then on the
// /4 ops naming RID() are canvas-texture-headless refusals (sticky), while a rendered host keeps
// writing null. An unknown non-null RID is unknown-texture.
void test_geometry_texture_ambiguity() {
  Mirror h;
  bind_root(&h);
  h.set_canvas_texture_headless(true);
  h.canvas_item_create(100, 1);
  h.set_parent(100, kRootCanvas, 1);
  h.add_primitive(100, {{0, 0}, {4, 0}, {0, 4}}, {kRed}, {}, 0, true, 1);
  check(item(h.snapshot(1, 1).state, 1)->commands[0].kind == CommandKind::AddPolygon &&
            !item(h.snapshot(1, 1).state, 1)->commands[0].has_tex,
        "headless, no canvas texture yet: RID() is tex null");
  h.canvas_texture_create(0, 2);  // the dummy storage hands back RID()
  h.add_primitive(100, {{0, 0}, {4, 0}, {0, 4}}, {kRed}, {}, 0, true, 2);
  h.add_nine_patch(100, kRect, kRect, 0, {1, 1}, {1, 1}, 0, 0, true, kRed, 2);
  h.add_line(100, {0, 0}, {4, 4}, kRed, 1.0f, false, 2);  // no texture argument: unaffected
  h.add_triangle_array(100, {0, 1, 2}, {{0, 0}, {4, 0}, {0, 4}}, {}, {}, false, 777, -1, 2);
  const Snapshot s = h.snapshot(2, 2).state;
  const auto &cmds = item(s, 1)->commands;
  check(cmds.size() == 5 && cmds[1].kind == CommandKind::Unsupported &&
            cmds[1].unsupported_reason == grc::rs2::UnsupportedCmdReason::CanvasTextureHeadless &&
            cmds[1].name == "canvas_item_add_polygon" &&
            cmds[2].unsupported_reason == grc::rs2::UnsupportedCmdReason::CanvasTextureHeadless &&
            cmds[2].name == "canvas_item_add_nine_patch",
        "after a headless canvas_texture_create, RID() on a /4 op is canvas-texture-headless");
  check(cmds.size() == 5 && cmds[0].kind == CommandKind::AddPolygon,
        "a command recorded before the canvas texture existed keeps tex null");
  check(cmds.size() == 5 && cmds[3].kind == CommandKind::AddLine,
        "ops without a texture argument are never ambiguous");
  check(cmds.size() == 5 && cmds[4].kind == CommandKind::Unsupported &&
            cmds[4].unsupported_reason == grc::rs2::UnsupportedCmdReason::UnknownTexture,
        "an unknown non-null RID is unknown-texture");
  check(item_entries(s) ==
            std::vector<Entry>{
                {1, "canvas_item_add_nine_patch", UnsupportedReason::CanvasTextureHeadless},
                {1, "canvas_item_add_polygon", UnsupportedReason::CanvasTextureHeadless},
                {1, "canvas_item_add_triangle_array", UnsupportedReason::UnknownTexture}},
        "item-level entries for the refused draws");
  h.reset();
  h.set_root(kRootViewport, kRootCanvas, kRootXform);
  h.set_canvas_texture_headless(true);
  h.canvas_item_create(100, 1);
  h.set_parent(100, kRootCanvas, 1);
  h.add_primitive(100, {{0, 0}, {4, 0}, {0, 4}}, {kRed}, {}, 0, false, 1);
  check(item(h.snapshot(1, 1).state, 1)->commands[0].kind == CommandKind::AddPrimitive,
        "reset() clears the canvas-texture-created flag");

  // The opt-in headless shim: the create
  // carries a private, non-null RID, so RID() stays unambiguous on a headless host and the
  // canvas texture itself is drawable.
  Mirror sh;
  bind_root(&sh);
  sh.set_canvas_texture_headless(true);
  const std::uint64_t kPrivate = (0x47524354ull << 32) | 0x80000000ull;
  sh.canvas_texture_create(kPrivate, 1);
  sh.canvas_item_create(100, 1);
  sh.set_parent(100, kRootCanvas, 1);
  sh.add_primitive(100, {{0, 0}, {4, 0}, {0, 4}}, {kRed}, {}, 0, true, 1);
  sh.add_primitive(100, {{0, 0}, {4, 0}, {0, 4}}, {kRed}, {}, kPrivate, true, 1);
  const Snapshot ss = sh.snapshot(1, 1).state;
  const auto &sc = item(ss, 1)->commands;
  check(sc.size() == 2 && sc[0].kind == CommandKind::AddPolygon && !sc[0].has_tex,
        "headless with a shim RID canvas texture: RID() is still tex null");
  check(sc.size() == 2 && sc[1].kind == CommandKind::AddPolygon && sc[1].has_tex,
        "headless with a shim RID canvas texture: the canvas texture itself is drawable");
  check(item_entries(ss).empty(), "headless with a shim RID canvas texture: nothing refused");

  Mirror r;  // a rendered host: never headless, so RID() always means no texture
  bind_root(&r);
  r.canvas_texture_create(900, 1);
  r.canvas_item_create(100, 1);
  r.set_parent(100, kRootCanvas, 1);
  r.add_primitive(100, {{0, 0}, {4, 0}, {0, 4}}, {kRed}, {}, 0, true, 1);
  check(item(r.snapshot(1, 1).state, 1)->commands[0].kind == CommandKind::AddPolygon &&
            !item(r.snapshot(1, 1).state, 1)->commands[0].has_tex,
        "rendered host with a canvas texture: RID() is still tex null");
}

// perturb-vertex: from its frame on, the first point's x of every
// line/polyline/multiline/primitive/polygon/triangle-array command gains +1.0; earlier commands,
// circles and other points never move.
void test_perturb_vertex() {
  using grc::rs2::Point2;
  Mirror m;
  bind_root(&m);
  m.set_perturb_vertex(21);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.add_line(100, {8, 8}, {16, 8}, kRed, 2.0f, false, 20);
  m.add_line(100, {8, 8}, {16, 8}, kRed, 2.0f, false, 21);
  m.add_polyline(100, {{1, 1}, {2, 2}}, {kRed}, 1.0f, false, false, 21);
  m.add_polyline(100, {{1, 1}, {2, 2}}, {kRed}, 1.0f, false, true, 21);
  m.add_primitive(100, {{1, 1}, {2, 2}, {3, 1}}, {kRed}, {}, 0, false, 21);
  m.add_primitive(100, {{1, 1}, {2, 2}, {3, 1}}, {kRed}, {}, 0, true, 21);
  m.add_triangle_array(100, {0, 1, 2}, {{1, 1}, {2, 2}, {3, 1}}, {}, {}, false, 0, -1, 21);
  m.add_circle(100, {5, 5}, 3.0f, kRed, false, 21);
  const Snapshot snap = m.snapshot(1, 21).state;
  const auto &cmds = item(snap, 1)->commands;
  check(cmds[0].line_from == Point2{8, 8}, "before the sabotage frame nothing moves");
  check(cmds[1].line_from == Point2{9, 8} && cmds[1].line_to == Point2{16, 8},
        "add_line: from.x + 1, to unchanged");
  bool all = true;
  for (int i = 2; i <= 6; ++i) {
    all = all && cmds[i].points[0] == Point2{2, 1} && cmds[i].points[1] == Point2{2, 2};
  }
  check(all, "polyline, multiline, primitive, polygon, triangle array: points[0].x + 1 only");
  check(cmds[7].circle_position == Point2{5, 5}, "add_circle is outside perturb-vertex's scope");
}

// render-stream.md "Draw commands": the msdf draw is a /3
// command with its outline, px_range and scale, follows add_texture_rect_region's texture rules,
// honours omit-op and treats an unknown item as pre-existing-object.
void test_msdf_command_with_outline() {
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadPtr page_bytes;
  const auto page = rgba8_copy(8, 8, fill(8, 8, 0), &page_bytes);
  m.texture_2d_create(500, page, page_bytes, 1);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  const Rect4 rect = {3.5f, -12.25f, 10.75f, 14.0f};
  const Rect4 flipped = {20.0f, 0.0f, -6.0f, 9.0f};
  const Rect4 src = {1, 1, 15, 20};
  const Color4 colour = {1, 0.8f, 0.2f, 1};
  m.add_msdf_texture_rect_region(100, rect, 500, src, colour, 0, 24.0f, 0.5f, 1);
  m.add_msdf_texture_rect_region(100, flipped, 500, src, kGreen, 4, 24.0f, 0.5f, 1);
  const grc::rs::Captured c = m.snapshot(1, 1);
  const auto *it = item(c.state, 1);
  check(it != nullptr && it->commands.size() == 2 && it->content_version ==
            grc::rs::command_list_digest(it->commands.vector()),
        "both MSDF commands contribute to the digest");
  if (it == nullptr || it->commands.size() != 2) return;
  const auto &a = it->commands[0];
  const auto &b = it->commands[1];
  check(a.kind == CommandKind::AddMsdfTextureRectRegion && a.has_tex && a.tex == 1 &&
            a.rect == rect && a.src == src && a.modulate == colour && a.msdf_outline == 0 &&
            a.msdf_px_range == 24.0f && a.msdf_scale == 0.5f,
        "the fill pass carries the engine's arguments exactly (outline 0)");
  check(b.kind == CommandKind::AddMsdfTextureRectRegion && b.rect == flipped &&
            b.msdf_outline == 4 && b.modulate == kGreen,
        "the outline pass keeps outline 4 and a negative width as given");
  check(c.state.unsupported.empty(), "a supported msdf command derives no unsupported entry");
  check(c.payloads.count(page.hash) == 1, "the page's payload is published");
  // The page stays referenced by the msdf command alone: freeing it leaves a tombstone.
  m.free_rid(500, 2);
  const Snapshot s2 = m.snapshot(2, 2).state;
  check(texture(s2, 1) != nullptr && texture(s2, 1)->status == grc::rs2::TextureStatus::Freed,
        "a freed page an msdf command names stays as a freed tombstone");
}

void test_msdf_unknown_texture() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.add_msdf_texture_rect_region(100, kRect, 0xdead, kRect, kRed, 0, 24.0f, 1.0f, 1);
  const Snapshot s = m.snapshot(1, 1).state;
  const auto *it = item(s, 1);
  check(it != nullptr && it->commands.size() == 1 &&
            it->commands[0].kind == CommandKind::Unsupported &&
            it->commands[0].name == "canvas_item_add_msdf_texture_rect_region" &&
            it->commands[0].unsupported_reason == grc::rs2::UnsupportedCmdReason::UnknownTexture,
        "an msdf command naming a RID never created is unsupported/unknown-texture in place");
  check(item_entries(s) == std::vector<Entry>{{1, "canvas_item_add_msdf_texture_rect_region",
                                               UnsupportedReason::UnknownTexture}},
        "with its derived item-level unknown-texture entry");
  // An unsupported page (refused format) gives the derived unsupported-texture entry.
  grc::rs::PayloadCopy refused;
  refused.status = "unsupported";
  refused.reason = "unsupported-format";
  refused.format = 11;
  refused.width = 4;
  refused.height = 4;
  refused.mipmaps_known = true;
  m.texture_2d_create(600, refused, nullptr, 2);
  m.clear(100, 2);
  m.add_msdf_texture_rect_region(100, kRect, 600, kRect, kRed, 0, 24.0f, 1.0f, 2);
  check(item_entries(m.snapshot(2, 2).state) ==
            std::vector<Entry>{{1, "canvas_item_add_msdf_texture_rect_region",
                                UnsupportedReason::UnsupportedTexture}},
        "an msdf command naming an unsupported entry derives unsupported-texture");
  // An unknown item is pre-existing-object, as for every other tap.
  m.add_msdf_texture_rect_region(999, kRect, 600, kRect, kRed, 0, 24.0f, 1.0f, 2);
  check(has_failure(m.snapshot(3, 2).state, FailureReason::PreExistingObject),
        "an msdf draw on an unknown item is pre-existing-object");
}

void test_msdf_omit_op() {
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadPtr page_bytes;
  const auto page = rgba8_copy(8, 8, fill(8, 8, 0), &page_bytes);
  m.texture_2d_create(500, page, page_bytes, 1);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.set_omit_op("canvas_item_add_msdf_texture_rect_region", 2);
  m.add_msdf_texture_rect_region(100, kRect, 500, kRect, kRed, 0, 24.0f, 1.0f, 1);
  const auto version = item(m.snapshot(1, 1).state, 1)->content_version;
  const uint64_t e = m.epoch();
  m.add_msdf_texture_rect_region(100, kRect, 500, kRect, kRed, 0, 24.0f, 1.0f, 2);
  const Snapshot s = m.snapshot(1, 2).state;
  check(item(s, 1)->commands.size() == 1 && item(s, 1)->content_version == version && m.epoch() == e,
        "omit-op drops the msdf draw from its frame on: no command, no bump, no epoch");
  check(m.stats().dropped_omit_op == 1, "the dropped msdf draw is counted");
}

// From the sabotage frame on, the mirror records rect.x +
// 0.25 for both glyph commands, nothing else.
void test_perturb_glyph() {
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadPtr page_bytes;
  const auto page = rgba8_copy(8, 8, fill(8, 8, 0), &page_bytes);
  m.texture_2d_create(500, page, page_bytes, 1);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.set_perturb_glyph(3);
  const Rect4 rect = {10, 20, 8, 9};
  const Rect4 src = {1, 2, 8, 9};
  m.add_texture_rect_region(100, rect, 500, src, kRed, false, false, 2);
  m.add_msdf_texture_rect_region(100, rect, 500, src, kRed, 0, 24.0f, 1.0f, 2);
  m.add_texture_rect_region(100, rect, 500, src, kRed, false, false, 3);
  m.add_msdf_texture_rect_region(100, rect, 500, src, kRed, 4, 24.0f, 1.0f, 3);
  m.add_texture_rect(100, rect, 500, false, kRed, false, 3);
  m.add_rect(100, rect, kRed, false, 3);
  const Snapshot s = m.snapshot(1, 3).state;
  const auto &c = item(s, 1)->commands;
  const Rect4 moved = {10.25f, 20, 8, 9};
  check(c.size() == 6 && c[0].rect == rect && c[1].rect == rect,
        "before the sabotage frame both glyph commands are recorded as given");
  check(c.size() == 6 && c[2].rect == moved && c[3].rect == moved && c[2].src == src &&
            c[3].src == src && c[3].msdf_outline == 4,
        "from the sabotage frame rect.x gains 0.25 on region and msdf commands, src untouched");
  check(c.size() == 6 && c[4].rect == rect && c[5].rect == rect,
        "add_texture_rect and add_rect are not glyph commands and stay as given");
  m.reset();
  m.set_root(kRootViewport, kRootCanvas, kRootXform);
  m.texture_2d_create(500, page, page_bytes, 1);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.add_texture_rect_region(100, rect, 500, src, kRed, false, false, 9);
  check(item(m.snapshot(1, 9).state, 1)->commands[0].rect == rect, "reset() turns it off");
}

// Calibrator 7: canvas_item_attach_skeleton with a non-null skeleton is
// reported in Snapshot::unsupported only, exactly like a non-null material (set_material), under
// its own op name, and never bumps content_version. attach_skeleton(RID()) (the spike's and
// Polygon2D's per-draw call) is free: it clears the flag again when already clear.
void test_attach_skeleton_tap() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.add_rect(100, kRect, kGreen, false, 1);
  const auto version = item(m.snapshot(1, 1).state, 1)->content_version;
  m.attach_skeleton(100, 0, 1);  // RID(): free, no state change
  Snapshot s = m.snapshot(1, 1).state;
  check(!has_skeleton_entry(s, 1), "a null skeleton gives no unsupported-state entry");
  check(item(s, 1)->content_version == version, "the null skeleton leaves content_version unchanged");

  m.attach_skeleton(100, 0x55, 2);
  s = m.snapshot(2, 2).state;
  check(has_skeleton_entry(s, 1), "a non-null skeleton gives an unsupported-state entry");
  check(item(s, 1)->content_version == version, "the unsupported skeleton leaves content_version unchanged");
  check(s.unsupported.size() == 1 && s.unsupported[0].op == "canvas_item_attach_skeleton" &&
            s.unsupported[0].reason == UnsupportedReason::UnsupportedState,
        "one item-level entry, reason unsupported-state");

  m.attach_skeleton(100, 0, 3);
  s = m.snapshot(3, 3).state;
  check(!has_skeleton_entry(s, 1), "a null skeleton clears the unsupported-state entry");

  // An unknown item is the same pre-existing-object failure every other tap gives.
  m.attach_skeleton(999, 0x55, 3);
  check(m.snapshot(3, 3).state.failures.size() == 1, "an unknown item fails like any other tap");
}

// --- meshes (render-stream.md "Meshes") ---------

// A GRM1 surface the way a mesh hook hands it to the mirror: `n` 2D vertices whose first x is
// `x0`, triangles, no colour/UV/index, an AABB at (x0, 0).
grc::rs::MeshSurfaceInput mesh_input(float x0, uint32_t n = 3) {
  std::vector<uint8_t> vertices(8 * n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    const float xy[2] = {x0 + static_cast<float>(i), static_cast<float>(i % 2)};
    std::memcpy(vertices.data() + 8 * i, xy, sizeof(xy));
  }
  const uint64_t format = grc::rs::kArrayFormatVertex | grc::rs::kArrayFlagUse2dVertices;
  const grc::AABB aabb = {{x0, 0, 0}, {static_cast<float>(n), 1, 0}};
  const grc::Vector4 uv = {0, 0, 0, 0};
  grc::rs::MeshSurfaceInput input;
  auto payload = std::make_shared<grc::rs::PayloadBytes>(grc::rs::encode_payload(
      3, format, n, 0, aabb, uv, vertices.data(), vertices.size(), nullptr, 0, nullptr, 0,
      nullptr, 0));
  input.copy.status = "ok";
  input.copy.primitive = 3;
  input.copy.format = format;
  input.copy.vertex_count = n;
  input.copy.index_count = 0;
  input.copy.hash = grc::sha256_hex(payload->data(), payload->size());
  input.bytes = std::move(payload);
  return input;
}

// HC3: a region write that turns a surface's payload into `to`'s (same size): the whole payload,
// from byte 0 -- the mirror writes any region the hook names. The pointer is valid until the next
// call (each test passes it straight to mesh_surface_update_region).
const grc::rs::MeshRegionWrite *whole(const grc::rs::MeshSurfaceInput &to) {
  static grc::rs::MeshRegionWrite write;
  write.offset = 0;
  write.data = to.bytes->data();
  write.size = to.bytes->size();
  return &write;
}

grc::rs::MeshSurfaceInput refused_input(const char *reason) {
  grc::rs::MeshSurfaceInput input;
  input.copy.status = "unsupported";
  input.copy.reason = reason;
  input.copy.primitive = 3;
  input.copy.format = grc::rs::kArrayFormatVertex | grc::rs::kArrayFlagCompressAttributes;
  input.copy.vertex_count = 3;
  input.copy.index_count = 0;
  return input;
}

const grc::rs2::MeshEntry *mesh(const Snapshot &s, uint32_t id) {
  for (const auto &m : s.meshes) {
    if (m.id == id) return &m;
  }
  return nullptr;
}

bool has_entry(const Snapshot &s, uint32_t item_id, const std::string &op,
               UnsupportedReason reason) {
  for (const auto &u : s.unsupported) {
    if (u.has_item && u.item == item_id && u.op == op && u.reason == reason) return true;
  }
  return false;
}

// Ids, versions (+1 per accepted call, the hook log's counting), whole-surface payloads, the
// custom AABB, removal renumbering and clear; the snapshot pins every ok surface's payload.
void test_mesh_table_lifecycle() {
  using grc::rs2::MeshStatus;
  Mirror m;
  bind_root(&m);
  const auto a = mesh_input(0);
  const auto b = mesh_input(10, 4);
  m.mesh_create(0x500, 1);
  m.mesh_add_surface(0x500, a, 1);
  m.mesh_add_surface(0x500, b, 1);
  m.mesh_create_from_surfaces(0x600, {mesh_input(20)}, 1);
  grc::rs::Captured cap = m.snapshot(1, 1);
  const auto *m1 = mesh(cap.state, 1);
  const auto *m2 = mesh(cap.state, 2);
  check(cap.state.meshes.size() == 2 && m1 != nullptr && m2 != nullptr,
        "two meshes, ids 1 and 2 in creation order (their own counter)");
  check(m1 != nullptr && m1->version == 3 && m1->status == MeshStatus::Ok &&
            m1->surfaces.size() == 2 && m1->surfaces[0].hash == a.copy.hash &&
            m1->surfaces[1].hash == b.copy.hash &&
            m1->surfaces[0].payload_bytes == a.bytes->size() && m1->has_aabb &&
            m1->surfaces[1].vertex_count == 4 &&
            m1->surfaces[0].primitive == grc::rs2::Primitive::Triangles,
        "create + two adds: version 3, both surfaces with hash, whole-payload bytes, counts");
  check(m2 != nullptr && m2->version == 1 && m2->surfaces.size() == 1,
        "create_from_surfaces: version 1 with its surface");
  check(cap.payloads.size() == 3 && cap.payloads.count(a.copy.hash) == 1 &&
            cap.payloads.at(a.copy.hash).get() == a.bytes.get(),
        "the snapshot pins every ok surface's payload, shared, never copied");

  // DF's spine pattern: three accepted calls in one frame give one snapshot, version + 3.
  const auto a2 = mesh_input(1);
  m.mesh_surface_update_region(0x500, "mesh_surface_update_vertex_region", 0, true, whole(a2), 2);
  m.mesh_surface_update_region(0x500, "mesh_surface_update_attribute_region", 0, true, whole(a2), 2);
  m.mesh_set_custom_aabb(0x500, {0, -2, 0, 128, 68, 0}, 2);
  m.mesh_surface_update_region(0x500, "mesh_surface_update_vertex_region", 5, false, nullptr, 2);
  m.mesh_surface_update_region(0x999, "mesh_surface_update_vertex_region", 0, true, whole(a2), 2);
  cap = m.snapshot(2, 2);
  m1 = mesh(cap.state, 1);
  check(m1 != nullptr && m1->version == 6 && m1->surfaces[0].hash == a2.copy.hash &&
            m1->custom_aabb[1] == -2.0f && m1->custom_aabb[4] == 68.0f,
        "two applied region updates and a custom AABB: version 6, the new surface payload, the AABB");
  check(cap.payloads.count(a.copy.hash) == 0 && cap.payloads.count(a2.copy.hash) == 1,
        "the superseded surface payload is no longer pinned");
  check(m.stats().mesh_unknown == 1, "an update of an unknown mesh RID is counted, changes nothing");

  m.mesh_surface_remove(0x500, 0, 3);
  m.mesh_surface_remove(0x500, 7, 3);
  cap = m.snapshot(3, 3);
  m1 = mesh(cap.state, 1);
  check(m1 != nullptr && m1->version == 7 && m1->surfaces.size() == 1 &&
            m1->surfaces[0].hash == b.copy.hash,
        "remove(0): surface 1 renumbers to 0, version + 1; an out-of-range remove changes nothing");
  m.mesh_clear(0x500, 4);
  cap = m.snapshot(4, 4);
  m1 = mesh(cap.state, 1);
  check(m1 != nullptr && m1->version == 8 && m1->surfaces.empty() &&
            m1->status == MeshStatus::Ok && m1->custom_aabb[4] == 68.0f,
        "clear: no surfaces, ok, version + 1, the custom AABB kept");
  check(m.stats().live_meshes == 2, "stats: two live meshes");
}

// A mesh an add_mesh names becomes a `freed` tombstone (f null, surfaces []), which leaves the
// table at the first snapshot nothing names it; an unnamed one leaves at once; the add_mesh
// command carries the mesh id, transform, modulate and texture (D11).
void test_mesh_add_mesh_and_tombstones() {
  using grc::rs2::MeshStatus;
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.mesh_create(0x500, 1);
  m.mesh_add_surface(0x500, mesh_input(0), 1);
  m.mesh_create(0x600, 1);
  m.add_mesh(100, 0x500, {1, 0, 0, 1, 4, 5}, kRed, 0, 1);
  grc::rs::Captured cap = m.snapshot(1, 1);
  const auto &cmds = item(cap.state, 1)->commands;
  check(cmds.size() == 1 && cmds[0].kind == CommandKind::AddMesh && cmds[0].mesh == 1 &&
            !cmds[0].has_tex && cmds[0].transform[4] == 4.0f && cmds[0].modulate == kRed,
        "add_mesh: mesh id 1, tex null for RID(), transform and modulate as given");
  m.free_rid(0x600, 2);
  m.free_rid(0x500, 2);
  cap = m.snapshot(2, 2);
  const auto *m1 = mesh(cap.state, 1);
  check(m1 != nullptr && m1->status == MeshStatus::Freed && !m1->has_aabb &&
            m1->surfaces.empty() && m1->version == 2 && mesh(cap.state, 2) == nullptr,
        "free of a named mesh: a freed tombstone, version unchanged; an unnamed one leaves");
  check(cap.payloads.empty(), "a tombstone pins no payload");
  // Recreation in one frame (DF's step 5): free, create, clear, add_mesh of the new id.
  m.mesh_create(0x500, 3);  // the recycled RID value is a new id
  m.mesh_add_surface(0x500, mesh_input(3), 3);
  m.clear(100, 3);
  m.add_mesh(100, 0x500, {1, 0, 0, 1, 0, 0}, kGreen, 0, 3);
  cap = m.snapshot(3, 3);
  check(mesh(cap.state, 1) == nullptr && mesh(cap.state, 3) != nullptr &&
            item(cap.state, 1)->commands[0].mesh == 3,
        "recreation: the new id arrives and the old tombstone leaves in the same snapshot");
  // The patch between them carries the mesh change: removed 1, entry 3.
  const grc::rs2::Transaction patch = grc::rs2::make_patch(m.snapshot(2, 2).state, cap.state);
  m.free_rid(0x500, 4);
  m.mesh_set_custom_aabb(0x500, {1, 1, 0, 1, 1, 0}, 4);
  cap = m.snapshot(4, 4);
  check(mesh(cap.state, 3) != nullptr && mesh(cap.state, 3)->status == MeshStatus::Freed &&
            mesh(cap.state, 3)->version == 2,
        "a tap on a freed mesh RID changes nothing");
  m.clear(100, 5);
  cap = m.snapshot(5, 5);
  check(cap.state.meshes.empty(), "once no command names it the tombstone leaves the table");
}

// D7/D15: a refused surface makes the entry `unsupported` (surfaces []); an add_mesh naming it
// derives `unsupported-mesh`; an unknown mesh RID is an `unknown-mesh` command; clear makes the
// entry ok again.
void test_mesh_unsupported_and_unknown() {
  using grc::rs2::MeshStatus;
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.mesh_create(0x500, 1);
  m.mesh_add_surface(0x500, mesh_input(0), 1);
  m.mesh_add_surface(0x500, refused_input("mesh-format"), 1);
  m.add_mesh(100, 0x500, {1, 0, 0, 1, 0, 0}, kRed, 0, 1);
  m.add_mesh(100, 0x777, {1, 0, 0, 1, 0, 0}, kRed, 0, 1);
  grc::rs::Captured cap = m.snapshot(1, 1);
  const auto *m1 = mesh(cap.state, 1);
  check(m1 != nullptr && m1->status == MeshStatus::Unsupported && m1->has_reason &&
            m1->reason == grc::rs2::MeshReason::MeshFormat && m1->surfaces.empty() &&
            m1->has_aabb,
        "a refused surface: unsupported, mesh-format, surfaces [], f present");
  check(cap.payloads.empty(), "an unsupported mesh pins nothing");
  const auto &cmds = item(cap.state, 1)->commands;
  check(cmds.size() == 2 && cmds[0].kind == CommandKind::AddMesh &&
            cmds[1].kind == CommandKind::Unsupported &&
            cmds[1].unsupported_reason == grc::rs2::UnsupportedCmdReason::UnknownMesh &&
            cmds[1].name == "canvas_item_add_mesh",
        "an unknown mesh RID: an unsupported unknown-mesh command in place");
  check(has_entry(cap.state, 1, "canvas_item_add_mesh", UnsupportedReason::UnsupportedMesh) &&
            has_entry(cap.state, 1, "canvas_item_add_mesh", UnsupportedReason::UnknownMesh),
        "item-level unsupported-mesh and unknown-mesh entries");
  // A region update on the refused surface: version + 1 only.
  m.mesh_surface_update_region(0x500, "mesh_surface_update_vertex_region", 1, true, nullptr, 2);
  check(mesh(m.snapshot(2, 2).state, 1)->version == 4, "an update of a refused surface: v + 1");
  m.mesh_surface_remove(0x500, 1, 3);
  cap = m.snapshot(3, 3);
  check(mesh(cap.state, 1)->status == MeshStatus::Ok && mesh(cap.state, 1)->surfaces.size() == 1 &&
            !has_entry(cap.state, 1, "canvas_item_add_mesh", UnsupportedReason::UnsupportedMesh),
        "once its refused surface is removed the entry is ok again");
}

// omit-op on a mesh tap drops it (no version), as the hook log does; perturb-vertex moves the
// first vertex x of every payload taken from its frame on (Q3c), re-hashed, never the engine's.
void test_mesh_omit_op_and_perturb_vertex() {
  Mirror m;
  bind_root(&m);
  m.set_omit_op("mesh_surface_update_vertex_region", 21);
  m.mesh_create(0x500, 1);
  m.mesh_add_surface(0x500, mesh_input(0), 1);
  const auto b = mesh_input(5);
  m.mesh_surface_update_region(0x500, "mesh_surface_update_vertex_region", 0, true, whole(b), 21);
  grc::rs::Captured cap = m.snapshot(1, 21);
  check(mesh(cap.state, 1)->version == 2 && mesh(cap.state, 1)->surfaces[0].hash != b.copy.hash,
        "omit-op: the omitted region update changes nothing");
  m.mesh_surface_update_region(0x500, "mesh_surface_update_attribute_region", 0, true, whole(b), 21);
  check(mesh(m.snapshot(2, 21).state, 1)->surfaces[0].hash == b.copy.hash,
        "another op still applies");

  Mirror p;
  bind_root(&p);
  p.set_perturb_vertex(21);
  const auto early = mesh_input(0);
  const auto late = mesh_input(7);
  p.mesh_create(0x500, 1);
  p.mesh_add_surface(0x500, early, 20);
  p.mesh_create(0x600, 1);
  p.mesh_add_surface(0x600, late, 21);
  cap = p.snapshot(1, 21);
  const auto &s1 = mesh(cap.state, 1)->surfaces[0];
  const auto &s2 = mesh(cap.state, 2)->surfaces[0];
  check(s1.hash == early.copy.hash, "a payload taken before the sabotage frame is untouched");
  bool moved = false;
  if (s2.hash != late.copy.hash && cap.payloads.count(s2.hash) == 1) {
    const grc::rs::PayloadBytes &bytes = *cap.payloads.at(s2.hash);
    const grc::rs::PayloadBytes &truth = *late.bytes;
    const uint32_t meta_len = static_cast<uint32_t>(truth[8]) | (truth[9] << 8);
    const size_t off = 12 + meta_len + 40;
    float x = 0;
    float y = 0;
    std::memcpy(&x, bytes.data() + off, 4);
    std::memcpy(&y, bytes.data() + off + 4, 4);
    moved = x == 8.0f && y == 0.0f && bytes.size() == truth.size() &&
            grc::sha256_hex(bytes.data(), bytes.size()) == s2.hash;
    for (size_t i = 0; i < truth.size(); ++i) {
      if ((i < off || i >= off + 4) && bytes[i] != truth[i]) moved = false;
    }
  }
  check(moved, "perturb-vertex: only the first vertex x moves, +1.0, and the hash is the copy's");
  check(*late.bytes == *mesh_input(7).bytes, "the hook's own payload is not modified");
}

// --- unknown items under Skip ------------------------------------

constexpr uint64_t kUnknownItem = 0xABC;    // an item created before arming
constexpr uint64_t kUnknownParent = 0x777;  // an unknown parent (an item or a canvas)

void skip_root(Mirror *mirror) {
  bind_root(mirror);
  mirror->set_unknown_item_policy(grc::rs2::UnknownItemPolicy::Skip);
}

std::vector<uint32_t> item_ids(const Snapshot &s) {
  std::vector<uint32_t> out;
  for (const auto &it : s.items) out.push_back(it.id);
  return out;
}

bool unknown_counts(const Snapshot &s, uint64_t rids, uint64_t withheld, uint64_t commands,
                    uint64_t calls) {
  const grc::rs2::UnknownItems &u = s.unknown_items;
  return u.present && u.unknown_rids == rids && u.withheld_items == withheld &&
         u.withheld_commands == commands && u.unknown_calls == calls;
}

// The state the wire carries, compared field by field (what resolve() must reproduce).
bool same_state(const Snapshot &a, const Snapshot &b) {
  if (a.canvases.size() != b.canvases.size() || a.items.size() != b.items.size()) return false;
  for (std::size_t i = 0; i < a.canvases.size(); ++i) {
    if (a.canvases[i].id != b.canvases[i].id || a.canvases[i].items != b.canvases[i].items)
      return false;
  }
  for (std::size_t i = 0; i < a.items.size(); ++i) {
    const auto &x = a.items[i];
    const auto &y = b.items[i];
    if (x.id != y.id || x.parent.kind != y.parent.kind || x.parent.id != y.parent.id ||
        x.children != y.children || x.content_version != y.content_version ||
        x.commands.size() != y.commands.size() || x.xform != y.xform || x.visible != y.visible ||
        x.draw_index != y.draw_index)
      return false;
  }
  const grc::rs2::UnknownItems &u = a.unknown_items;
  const grc::rs2::UnknownItems &v = b.unknown_items;
  return a.unsupported.size() == b.unsupported.size() && a.failures.size() == b.failures.size() &&
         u.present == v.present && u.unknown_rids == v.unknown_rids &&
         u.withheld_items == v.withheld_items && u.withheld_commands == v.withheld_commands &&
         u.unknown_calls == v.unknown_calls;
}

void test_skip_strict_default_unchanged() {
  Mirror m;
  bind_root(&m);
  m.set_parent(kUnknownItem, kRootCanvas, 1);
  Snapshot s = m.snapshot(1, 1).state;
  check(!s.unknown_items.present, "strict: no unknown_items account");
  check(has_failure(s, FailureReason::PreExistingObject), "strict: still pre-existing-object");
  // reset() restores Strict.
  Mirror n;
  skip_root(&n);
  bind_root(&n);
  n.set_parent(kUnknownItem, kRootCanvas, 1);
  s = n.snapshot(1, 1).state;
  check(!s.unknown_items.present && has_failure(s, FailureReason::PreExistingObject),
        "reset() returns to strict");
}

void test_skip_unknown_target() {
  Mirror m;
  skip_root(&m);
  m.canvas_item_create(100, 1);  // item 1
  m.set_parent(100, kRootCanvas, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  Snapshot s = m.snapshot(1, 1).state;
  check(unknown_counts(s, 0, 0, 0, 0), "skip: a clean session carries zeros");
  check(s.status() == grc::rs2::TransactionStatus::Ok, "skip: clean status ok");

  // A pre-existing item enters the tree and draws: every call is counted, none applied.
  m.set_parent(kUnknownItem, kRootCanvas, 2);
  m.set_visibility_layer(kUnknownItem, 1, 2);
  m.clear(kUnknownItem, 2);
  m.add_rect(kUnknownItem, kRect, kGreen, false, 2);
  m.set_transform(kUnknownItem, kRootXform, 3);
  s = m.snapshot(2, 3).state;
  check(s.failures.empty() && s.status() == grc::rs2::TransactionStatus::Ok,
        "skip: an unknown item is not a capture failure");
  check(unknown_counts(s, 1, 0, 0, 5), "skip: one unknown RID, five calls");
  check(item_ids(s) == std::vector<uint32_t>{1} && canvas(s, 1)->items == ids({1}),
        "skip: the known item is untouched");
  check(m.stats().unknown_rids_named == 1 && m.stats().unknown_calls == 5, "skip: stats");

  // An unknown canvas on the root viewport is counted too.
  m.viewport_set_canvas_transform(kRootViewport, 0x5555, kRootXform, 4);
  m.viewport_attach_canvas(kRootViewport, 0x5555, 4);
  s = m.snapshot(3, 4).state;
  check(s.failures.empty() && unknown_counts(s, 2, 0, 0, 7),
        "skip: an unknown canvas on the root viewport is an unknown RID, not a failure");
  check(canvas(s, 1)->xform == kRootXform, "skip: the root canvas is untouched");
}

void test_skip_unknown_parent() {
  Mirror m;
  skip_root(&m);
  // Created after arming, parented to an unknown RID: withheld with its whole subtree.
  m.canvas_item_create(100, 1);  // item 1
  m.canvas_item_create(101, 1);  // item 2
  m.canvas_item_create(102, 1);  // item 3, a drawing sibling on the root
  m.set_parent(100, kUnknownParent, 1);
  m.set_parent(101, 100, 1);
  m.set_parent(102, kRootCanvas, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  m.add_rect(101, kRect, kRed, false, 1);
  m.add_unsupported(101, "canvas_item_add_particles", 1);
  m.add_rect(102, kRect, kGreen, false, 1);
  // Withheld siblings would tie; a withheld item's entries are not published.
  m.canvas_item_create(103, 1);  // item 4, a second drawing child of item 1
  m.set_parent(103, 100, 1);
  m.add_rect(103, kRect, kRed, false, 1);
  Snapshot s = m.snapshot(1, 1).state;
  check(item_ids(s) == std::vector<uint32_t>{3}, "skip: items 1, 2 and 4 are withheld");
  check(canvas(s, 1)->items == ids({3}), "skip: only the clean item is on the root canvas");
  check(unknown_counts(s, 1, 3, 4, 1), "skip: 1 unknown RID, 3 withheld items holding 4 commands");
  check(s.unsupported.empty(), "skip: no entry (unsupported op, tie) for a withheld item");
  check(s.failures.empty(), "skip: no failure");

  // A tie between two *published* siblings is still declared.
  m.set_parent(100, kRootCanvas, 2);  // item 5 joins item 3 at 0
  s = m.snapshot(2, 2).state;
  check(item_ids(s) == (std::vector<uint32_t>{3, 5, 6, 7}), "skip: reparented out, published");
  check(canvas(s, 1)->items == ids({3, 5}) && item(s, 5)->children == ids({6, 7}),
        "skip: the subtree keeps its child order");
  check(unknown_counts(s, 1, 0, 0, 1), "skip: the unknown RID stays unknown until freed");
  check(ties(s) == (std::vector<Entry>{tie(3), tie(6)}) && item_entries(s).size() == 3,
        "skip: published items get their entries back (two ties + the particles op)");
  check(m.stats().rekeyed_items == 3, "skip: the returning subtree gets three fresh IDs");
}

void test_skip_reparent_into_and_out_of_withheld() {
  Mirror m;
  skip_root(&m);
  m.canvas_item_create(100, 1);  // item 1
  m.canvas_item_create(101, 1);  // item 2
  m.canvas_item_create(102, 1);  // item 3: withheld from the start
  m.set_parent(100, kRootCanvas, 1);
  m.set_parent(101, 100, 1);
  m.set_parent(102, kUnknownParent, 1);
  m.add_rect(101, kRect, kRed, false, 1);
  Snapshot s1 = m.snapshot(1, 1).state;
  check(item_ids(s1) == (std::vector<uint32_t>{1, 2}), "published subtree 1, 2");

  // Into a withheld *known* item: the published subtree leaves and is re-keyed.
  m.set_parent(100, 102, 2);
  Snapshot s2 = m.snapshot(2, 2).state;
  check(item_ids(s2).empty() && canvas(s2, 1)->items.empty(), "skip: subtree withheld");
  check(unknown_counts(s2, 1, 3, 1, 1), "skip: 3 withheld items, 1 command");
  check(m.stats().rekeyed_items == 2, "skip: both published items re-keyed (item 3 was not)");

  // Out again: published under fresh ids, never the old ones (id-reused).
  m.set_parent(100, kRootCanvas, 3);
  Snapshot s3 = m.snapshot(3, 3).state;
  check(item_ids(s3) == (std::vector<uint32_t>{6, 7}), "skip: ids 6 and 7 replace withheld 4 and 5");
  check(canvas(s3, 1)->items == ids({6}) && item(s3, 6)->children == ids({7}) &&
            item(s3, 7)->parent.kind == ParentKind::Item && item(s3, 7)->parent.id == 6,
        "skip: the re-keyed subtree is internally consistent");
  check(item(s3, 7)->commands.size() == 1, "skip: its commands survived the stay");
  check(unknown_counts(s3, 1, 1, 0, 1), "skip: item 3 alone still withheld");
  // A RID keeps addressing its item after the re-key.
  m.set_visible(101, false, 4);
  Snapshot s4 = m.snapshot(4, 4).state;
  check(!item(s4, 7)->visible, "skip: the RID follows the new id");

  // Directly into an unknown parent, after being published: re-keyed again.
  m.set_parent(100, kUnknownParent, 5);
  m.set_parent(100, kRootCanvas, 5);  // and back within the same frame
  Snapshot s5 = m.snapshot(5, 5).state;
  check(item_ids(s5) == (std::vector<uint32_t>{8, 9}), "skip: a round trip still re-keys");
}

void test_skip_free_unknown() {
  Mirror m;
  skip_root(&m);
  m.canvas_item_create(100, 1);  // item 1
  m.set_parent(100, kUnknownParent, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  Snapshot s = m.snapshot(1, 1).state;
  check(item_ids(s).empty() && unknown_counts(s, 1, 1, 1, 1), "withheld under the unknown RID");

  // The engine frees the unknown parent: dropped silently, the child is an orphan, published.
  m.free_rid(kUnknownParent, 2);
  s = m.snapshot(2, 2).state;
  check(m.stats().free_unknown == 0, "skip: a freed unknown RID is not free_unknown");
  check(unknown_counts(s, 0, 0, 0, 1), "skip: nothing withheld any more");
  check(item_ids(s) == std::vector<uint32_t>{2} && item(s, 2)->parent.kind == ParentKind::None,
        "skip: the orphan is published with no parent");
  check(s.failures.empty(), "skip: no failure");
  // Now an unknown RID again only if named again; a second free is an ordinary unknown free.
  m.free_rid(kUnknownParent, 3);
  check(m.stats().free_unknown == 1, "skip: a RID no longer remembered is free_unknown");

  // Freeing an unknown *item* the mirror only saw named.
  m.set_transform(kUnknownItem, kRootXform, 4);
  s = m.snapshot(3, 4).state;
  check(unknown_counts(s, 1, 0, 0, 2), "named once");
  m.free_rid(kUnknownItem, 5);
  s = m.snapshot(4, 5).state;
  check(unknown_counts(s, 0, 0, 0, 2) && m.stats().unknown_rids_named == 2,
        "skip: freed silently, still counted as named");

  // A recycled RID value created anew is a known item, not an unknown one.
  m.set_parent(kUnknownItem, kRootCanvas, 6);  // named again: unknown
  m.free_rid(kUnknownItem, 6);
  m.canvas_item_create(kUnknownItem, 6);
  m.set_parent(kUnknownItem, kRootCanvas, 6);
  s = m.snapshot(5, 6).state;
  check(unknown_counts(s, 0, 0, 0, 3) && item_ids(s) == (std::vector<uint32_t>{2, 3}),
        "skip: a created RID is known");
}

// A first appearance below the high-water mark fails just like an ID that disappeared.
void check_new_ids(const Snapshot &previous, const Snapshot &current, uint32_t &highest) {
  const auto before = highest;
  for (const auto &row : current.items) {
    check(row.id > before || item(previous, row.id),
          "skip: id-reused item " + std::to_string(row.id) + " after " + std::to_string(before));
    highest = std::max(highest, row.id);
  }
}

void test_skip_patch_full_equivalence() {
  Mirror m;
  skip_root(&m);
  std::vector<Snapshot> states;
  // 1: a clean subtree, a withheld one, a pre-existing item drawing.
  m.canvas_item_create(100, 1);
  m.canvas_item_create(101, 1);
  m.canvas_item_create(102, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.set_parent(101, 100, 1);
  m.set_parent(102, kUnknownParent, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  m.add_rect(101, kRect, kRed, false, 1);
  m.add_rect(102, kRect, kGreen, false, 1);
  m.add_rect(kUnknownItem, kRect, kGreen, false, 1);
  states.push_back(m.snapshot(1, 1).state);
  // 2: a published subtree moves under the withheld item.
  m.set_parent(100, 102, 2);
  states.push_back(m.snapshot(2, 2).state);
  // 3: the withheld item moves out (to the root) with its new child.
  m.set_parent(102, kRootCanvas, 3);
  m.set_draw_index(102, 4, 3);
  states.push_back(m.snapshot(3, 3).state);
  // 4: a redraw of a withheld-then-published item, and the unknown parent freed.
  m.clear(101, 4);
  m.add_rect(101, kRect, kGreen, false, 4);
  m.free_rid(kUnknownParent, 4);
  states.push_back(m.snapshot(4, 4).state);
  // 5: back under an unknown RID, then that RID freed in the same frame (orphaned, re-published).
  m.set_parent(100, kUnknownParent, 5);
  m.free_rid(kUnknownParent, 5);
  states.push_back(m.snapshot(5, 5).state);
  // 6: nothing changes.
  states.push_back(m.snapshot(6, 6).state);

  Snapshot resolved = grc::rs2::resolve(Snapshot(), grc::rs2::make_full(states[0]));
  check(same_state(resolved, states[0]), "skip: full of state 1 resolves to it");
  uint32_t highest = 0;
  check_new_ids({}, states[0], highest);
  for (std::size_t i = 1; i < states.size(); ++i) {
    const grc::rs2::Transaction patch = grc::rs2::make_patch(states[i - 1], states[i]);
    const grc::rs2::Transaction full = grc::rs2::make_full(states[i]);
    check(patch.unknown_items.present && full.unknown_items.present &&
              patch.unknown_items.withheld_items == full.unknown_items.withheld_items &&
              patch.unknown_items.unknown_calls == full.unknown_items.unknown_calls,
          "skip: unknown_items complete in patch and full (state " + std::to_string(i + 1) + ")");
    resolved = grc::rs2::resolve(resolved, patch);
    check(same_state(resolved, states[i]),
          "skip: patch chain resolves to the full state " + std::to_string(i + 1));
    check(same_state(grc::rs2::resolve(Snapshot(), full), states[i]),
          "skip: full resolves to state " + std::to_string(i + 1));
    check_new_ids(states[i - 1], states[i], highest);
  }
  check(unknown_counts(states[0], 2, 1, 1, 2), "state 1 account");
  check(unknown_counts(states[1], 2, 3, 3, 2), "state 2 account");
  check(unknown_counts(states[2], 2, 0, 0, 2), "state 3 account");
  check(unknown_counts(states[3], 1, 0, 0, 2), "state 4 account");
  check(unknown_counts(states[4], 1, 0, 0, 3), "state 5 account (unknown parent named again)");
  check(states[4].items.size() == 3, "state 5: the orphaned subtree is published again");
}

// --- shaders, materials, item and canvas material state -----------

// A shader code as the hook hands it over: classification plus the GRP1 payload.
grc::rs::ShaderCodeInput shader_input(const std::string &code, const char *status = "ok",
                                      const char *reason = "", bool builtin = false,
                                      const char *blend = "mix", const char *light = "normal") {
  grc::rs::ShaderCodeInput input;
  input.copy.status = status;
  input.copy.reason = reason;
  input.copy.mode = "canvas_item";
  input.copy.builtin = builtin;
  input.copy.builtin_blend_mode = blend;
  input.copy.builtin_light_mode = light;
  input.copy.code_bytes = static_cast<int64_t>(code.size());
  auto payload =
      std::make_shared<grc::rs::PayloadBytes>(grc::rs::encode_payload(code));
  input.copy.hash = grc::sha256_hex(payload->data(), payload->size());
  input.copy.payload_bytes = static_cast<int64_t>(payload->size());
  input.bytes = payload;
  return input;
}

grc::rs::DecodedParam scalar(const char *type, std::vector<double> f) {
  grc::rs::DecodedParam p;
  p.type = type;
  p.n = 1;
  p.f = std::move(f);
  return p;
}

const grc::rs2::ShaderEntry *shader(const Snapshot &s, uint32_t id) {
  for (const auto &e : s.shaders)
    if (e.id == id) return &e;
  return nullptr;
}

const grc::rs2::MaterialEntry *material(const Snapshot &s, uint32_t id) {
  for (const auto &e : s.materials)
    if (e.id == id) return &e;
  return nullptr;
}

bool has_entry(const Snapshot &s, uint32_t item_id, const char *op, UnsupportedReason reason) {
  for (const auto &u : s.unsupported)
    if (u.has_item && u.item == item_id && u.op == op && u.reason == reason) return true;
  return false;
}

const char kCimAdd[] = "shader_type canvas_item;\nrender_mode blend_add;\n";
const char kTint[] = "shader_type canvas_item;\nuniform vec4 tint;\nvoid fragment() {\n\tCOLOR = tint;\n}\n";

void test_material_tables_lifecycle() {
  using grc::rs2::ShaderStatus;
  using grc::rs2::VariantType;
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);  // item 1
  m.set_parent(100, kRootCanvas, 1);
  m.add_rect(100, kRect, kRed, false, 1);
  // CanvasItemMaterial.new() + the idle flush (Q1a): material_create, three params, then
  // shader_create + shader_set_code + material_set_shader.
  m.material_create(0x700, 1);
  m.material_set_param(0x700, "particles_anim_h_frames", scalar("int", {1}), 1);
  m.material_set_param(0x700, "particles_anim_v_frames", scalar("int", {1}), 1);
  m.material_set_param(0x700, "particles_anim_loop", scalar("bool", {0}), 1);
  m.set_material(100, 0x700, 1);
  const auto add = shader_input(kCimAdd, "ok", "", true, "add", "normal");
  m.shader_create(0x800, 1);
  m.shader_set_code(0x800, add, 1);
  m.material_set_shader(0x700, 0x800, 1);
  grc::rs::Captured cap = m.snapshot(1, 1);
  const Snapshot &s = cap.state;
  const auto *sh = shader(s, 1);
  const auto *mat = material(s, 1);
  check(s.shaders.size() == 1 && sh != nullptr && sh->version == 2 &&
            sh->status == ShaderStatus::Ok && sh->has_mode && sh->has_source &&
            sh->source == grc::rs2::ShaderSource::Payload && sh->hash == add.copy.hash &&
            sh->payload_bytes == add.bytes->size(),
        "shader_create + set_code: id 1, version 2, payload source, the hook's hash and size");
  check(sh != nullptr && sh->has_builtin &&
            sh->builtin.blend_mode == grc::rs2::BlendMode::Add &&
            sh->builtin.light_mode == grc::rs2::LightMode::Normal,
        "a recognized CanvasItemMaterial shader carries its builtin blend and light modes");
  check(cap.payloads.count(add.copy.hash) == 1 &&
            cap.payloads.at(add.copy.hash).get() == add.bytes.get(),
        "the snapshot pins the ok shader's GRP1 payload, shared");
  check(mat != nullptr && mat->version == 5 && mat->has_shader && mat->shader == 1 &&
            mat->params.size() == 3 && mat->params[0].name == "particles_anim_h_frames" &&
            mat->params[1].name == "particles_anim_loop" &&
            mat->params[2].name == "particles_anim_v_frames" &&
            mat->params[1].type == VariantType::Bool && mat->params[0].type == VariantType::Int &&
            mat->params[0].floats == std::vector<double>{1.0},
        "material: version 1 + 3 params + set_shader = 5, params sorted by name, typed values");
  const auto *it = item(s, 1);
  check(it != nullptr && it->has_material && it->material == 1 &&
            it->content_version == grc::rs::command_list_digest(it->commands.vector()),
        "the item names material 1; setting a material does not redraw (D9)");
  check(s.unsupported.empty(), "a supported material gives no unsupported entry (/5)");

  // D5: freeing the shader while the material names it nulls the material (version + 1).
  m.free_rid(0x800, 2);
  cap = m.snapshot(2, 2);
  mat = material(cap.state, 1);
  check(cap.state.shaders.empty() && mat != nullptr && !mat->has_shader && mat->version == 6,
        "free(shader): no tombstone; its material goes to shader null at version + 1");
  check(cap.payloads.empty(), "a freed shader's payload is no longer pinned");
  // Freeing the material resets every item naming it.
  m.free_rid(0x700, 3);
  cap = m.snapshot(3, 3);
  it = item(cap.state, 1);
  check(cap.state.materials.empty() && it != nullptr && !it->has_material,
        "free(material): no tombstone; the item's material goes to null");
  // Recreation gets new ids.
  m.material_create(0x700, 4);
  m.shader_create_from_code(0x801, shader_input(kTint), 4);
  m.material_set_shader(0x700, 0x801, 4);
  cap = m.snapshot(4, 4);
  check(material(cap.state, 2) != nullptr && shader(cap.state, 2) != nullptr &&
            shader(cap.state, 2)->version == 1 && !shader(cap.state, 2)->has_builtin,
        "a recreated material and a new shader take fresh ids; create_from_code is version 1");
}

// P3-CAP: the mirror republishes an unchanged material's parameters without rebuilding them (the
// same shared storage); any change (version + 1) rebuilds them with the new values, and the
// derived unsupported-material entry follows the rebuilt status.
void test_material_params_shared() {
  using grc::rs2::MaterialStatus;
  Mirror m;
  bind_root(&m);
  m.material_create(0x700, 1);
  m.material_set_param(0x700, "tint", scalar("color", {0.2, 0.4, 0.6, 1.0}), 1);
  m.canvas_item_create(0x100, 1);
  m.set_parent(0x100, kRootCanvas, 1);
  m.set_material(0x100, 0x700, 1);
  const Snapshot first = m.snapshot(1, 1).state;
  const Snapshot again = m.snapshot(2, 2).state;
  check(material(again, 1)->params.shares(material(first, 1)->params),
        "an unchanged material shares its parameters with the previous snapshot");
  m.material_set_param(0x700, "tint", scalar("color", {1.0, 0.4, 0.6, 1.0}), 3);
  const Snapshot changed = m.snapshot(3, 3).state;
  check(!material(changed, 1)->params.shares(material(first, 1)->params) &&
            material(changed, 1)->params[0].floats[0] == 1.0 &&
            material(first, 1)->params[0].floats[0] == 0.2,
        "a set parameter is rebuilt; the earlier snapshot keeps its own values");
  grc::rs::DecodedParam str;
  str.type = "string";
  str.status = "unsupported";
  str.reason = "param-type";
  m.material_set_param(0x700, "label", str, 4);
  const Snapshot bad = m.snapshot(4, 4).state;
  bool entry = false;
  for (const auto &u : bad.unsupported) {
    entry = entry || (u.has_item && u.op == "canvas_item_set_material");
  }
  check(material(bad, 1)->status == MaterialStatus::Unsupported && entry,
        "an unsupported parameter: the entry and its item's unsupported-material follow");
  m.material_set_param(0x700, "label", scalar("nil", {}), 5);
  const Snapshot fixed = m.snapshot(5, 5).state;
  entry = false;
  for (const auto &u : fixed.unsupported) {
    entry = entry || (u.has_item && u.op == "canvas_item_set_material");
  }
  check(material(fixed, 1)->status == MaterialStatus::Ok && !entry,
        "erased again: ok, and no unsupported-material entry");
}

void test_material_params() {
  using grc::rs2::MaterialReason;
  using grc::rs2::MaterialStatus;
  using grc::rs2::VariantType;
  Mirror m;
  bind_root(&m);
  grc::rs::PayloadPtr tex_bytes;
  m.texture_2d_create(0x500, rgba8_copy(4, 4, fill(4, 4, 10), &tex_bytes), tex_bytes, 1);  // tex 1
  m.material_create(0x700, 1);
  m.material_set_param(0x700, "tint", scalar("color", {0.2, 0.4, 0.6, 1.0}), 1);
  grc::rs::DecodedParam lv;
  lv.type = "float32";
  lv.packed = true;
  lv.n = 2;
  lv.f = {0.25, 0.5};
  m.material_set_param(0x700, "lv", lv, 1);
  grc::rs::DecodedParam tex;
  tex.type = "rid";
  tex.n = 1;
  tex.tex_rid = 0x500;
  m.material_set_param(0x700, "pal", tex, 1);
  Snapshot s = m.snapshot(1, 1).state;
  const auto *mat = material(s, 1);
  check(mat != nullptr && mat->status == MaterialStatus::Ok && mat->version == 4 &&
            mat->params.size() == 3 && mat->params[0].name == "lv" &&
            mat->params[0].type == VariantType::PackedFloat32Array && mat->params[0].n == 2 &&
            mat->params[1].name == "pal" && mat->params[1].type == VariantType::Rid &&
            mat->params[1].has_tex && mat->params[1].tex == 1 && mat->params[1].floats.empty() &&
            mat->params[2].floats.size() == 4,
        "a packed float32 array (n 2), a rid naming texture 1, a colour: sorted, typed");
  // OBJECT is rejected (no change, no version); NIL erases.
  grc::rs::DecodedParam object;
  object.type = "object";
  object.status = "unsupported";
  object.reason = "param-type";
  m.material_set_param(0x700, "tint", object, 2);
  s = m.snapshot(2, 2).state;
  check(material(s, 1)->version == 4 && material(s, 1)->params.size() == 3,
        "an OBJECT value is rejected: no change, no version (D6)");
  m.material_set_param(0x700, "tint", scalar("nil", {}), 3);
  s = m.snapshot(3, 3).state;
  check(material(s, 1)->version == 5 && material(s, 1)->params.size() == 2,
        "NIL erases the parameter, version + 1");
  // A texture a parameter names becomes a tombstone when freed, not a dangling id.
  m.free_rid(0x500, 4);
  s = m.snapshot(4, 4).state;
  check(s.textures.size() == 1 && s.textures[0].status == grc::rs2::TextureStatus::Freed,
        "a freed texture a material parameter names is kept as a tombstone");
  // An unsupported type makes the entry unsupported until that name is set again.
  grc::rs::DecodedParam str;
  str.type = "string";
  str.status = "unsupported";
  str.reason = "param-type";
  m.material_set_param(0x700, "label", str, 5);
  s = m.snapshot(5, 5).state;
  mat = material(s, 1);
  check(mat->status == MaterialStatus::Unsupported && mat->has_reason &&
            mat->reason == MaterialReason::ParamType && mat->params.size() == 2,
        "a param-type value: the entry is unsupported/param-type and the value is not carried");
  m.material_set_param(0x700, "label", scalar("float", {0.5}), 6);
  s = m.snapshot(6, 6).state;
  check(material(s, 1)->status == MaterialStatus::Ok && material(s, 1)->params.size() == 3,
        "setting that name to a supported value makes the entry ok again");
  grc::rs::DecodedParam unknown_tex = tex;
  unknown_tex.tex_rid = 0x999;
  m.material_set_param(0x700, "pal", unknown_tex, 7);
  s = m.snapshot(7, 7).state;
  check(material(s, 1)->reason == MaterialReason::UnknownTexture,
        "a rid naming an unknown texture makes the entry unknown-texture");
  // material_create_from_shader with an unknown shader RID.
  m.material_create_from_shader(0x701, 0x888, 8);
  s = m.snapshot(8, 8).state;
  check(material(s, 2) != nullptr && !material(s, 2)->has_shader &&
            material(s, 2)->reason == MaterialReason::UnknownShader,
        "create_from_shader with an unknown shader RID: shader null, unknown-shader");
}

void test_material_unresolved_shader_defaults() {
  using namespace grc::rs2;
  // Exercise both hook-created and late-adopted resources. Shadow compares each cached
  // snapshot with the independent full walk, including all resource and derived item fields.
  for (bool adopted : {false, true}) {
    Mirror m;
    bind_root(&m);
    m.set_hc_shadow(true);
    m.set_recover(true, true, true);
    // The adopter stages missing texture RIDs before binding defaults; these are scheduling
    // dependencies, rather than the owner-deduplicated diagnostic refusal notes.
    for (std::uint64_t rid : {0x900, 0x901, 0x902}) m.texture_stage_pending(rid);
    if (adopted) {
      m.shader_adopt(0x800, shader_input(kTint), 1);
      m.material_adopt(0x700, 1);
      m.material_set_shader(0x700, 0x800, 1);
    } else {
      m.shader_create_from_code(0x800, shader_input(kTint), 1);
      m.material_create_from_shader(0x700, 0x800, 1);
    }
    m.material_create_from_shader(0x701, 0x800, 1);  // a second user of the shader
    m.shader_create_from_code(0x801, shader_input(kTint), 1);
    m.material_create_from_shader(0x702, 0x801, 1);  // unrelated material
    for (std::uint64_t rid : {100, 101, 102}) {
      m.canvas_item_create(rid, 1);
      m.set_parent(rid, rid == 101 ? 100 : kRootCanvas, 1);
    }
    m.set_material(100, 0x700, 1);
    m.set_use_parent_material(101, true, 1);
    m.set_material(102, 0x701, 1);
    m.set_draw_index(102, 1, 1);
    Snapshot previous = m.snapshot(1, 1).state;
    std::uint64_t seq = 1;
    const auto capture = [&](bool unsupported, bool bumped) {
      ++seq;
      Snapshot current = m.snapshot(seq, seq).state;
      for (std::uint32_t id : {1, 2}) {
        const auto *mat = material(current, id);
        check(mat && mat->status == (unsupported ? MaterialStatus::Unsupported : MaterialStatus::Ok) &&
                  mat->has_reason == unsupported &&
                  (!unsupported || mat->reason == MaterialReason::UnknownTexture),
              "unresolved shader default: shared wire material is unsupported/unknown-texture");
        check(mat && mat->version == material(previous, id)->version + (bumped ? 1 : 0),
              "unresolved shader default transition bumps every bound material version once");
      }
      check(material_entry_difference(*material(current, 3), *material(previous, 3)) == nullptr,
            "shader default mutation leaves unrelated material unchanged");
      for (std::uint32_t id : {1, 2, 3}) {
        check(has_entry(current, id, "canvas_item_set_material",
                        UnsupportedReason::UnsupportedMaterial) == unsupported,
              "shared and inherited items agree with serialized effective material status");
      }
      const auto patch = make_patch(previous, current);
      check(patch.materials.size() == (bumped ? 2u : 0u),
            "shader default transition marks just its material users for the patch");
      check(encode_transaction(make_full(resolve(previous, patch))) ==
                encode_transaction(make_full(current)),
            "shader default transition: resolved patch equals full transaction byte for byte");
      check(m.stats().hc_shadow_mismatches == 0,
            "shader default transition: cached resources and derived entries equal full walk");
      previous = std::move(current);
    };
    m.shader_set_default_texture_parameter(0x800, "paints", 0x900, 0, 2);
    capture(true, true);  // default set on an already published material
    m.shader_set_default_texture_parameter(0x800, "paints", 0, 0, 3);
    capture(false, true);  // clearing the last unresolved binding restores support
    m.shader_set_default_texture_parameter(0x800, "paints", 0x900, 0, 4);
    capture(true, true);
    // A second unresolved array slot keeps the material unsupported until both resolve.
    m.shader_set_default_texture_parameter(0x800, "paints", 0x901, 1, 5);
    capture(true, false);
    grc::rs::PayloadPtr bytes;
    const auto copy = rgba8_copy(4, 4, fill(4, 4, 3), &bytes);
    m.texture_adopt(0x900, copy, bytes, AdoptedContent::Current, 6);
    capture(true, false);
    m.texture_adopt(0x901, copy, bytes, AdoptedContent::Current, 7);
    capture(false, true);  // late recovery of the last unresolved default
    m.texture_adopt(0x901, copy, bytes, AdoptedContent::Current, 8);
    capture(false, false);  // duplicate adoption and stale cleared dependency do nothing

    // RID rebinding retains the shader identity and its unresolved defaults. Binding a
    // material to it must use the same status as create_from_shader and adoption do.
    m.shader_set_default_texture_parameter(0x800, "paints", 0x902, 0, 9);
    capture(true, true);
    m.shader_rebind(0x800, 0x802);
    m.material_set_shader(0x700, 0x801, 10);
    auto rebound = m.snapshot(++seq, 10).state;
    check(material(rebound, 1)->status == MaterialStatus::Ok &&
              material(rebound, 1)->version == material(previous, 1)->version + 1 &&
              !has_entry(rebound, 2, "canvas_item_set_material", UnsupportedReason::UnsupportedMaterial),
          "rebinding to a resolved shader restores own and inherited material support");
    m.material_set_shader(0x700, 0x802, 11);
    const auto unresolved = m.snapshot(++seq, 11).state;
    check(material(unresolved, 1)->status == MaterialStatus::Unsupported &&
              material(unresolved, 1)->reason == MaterialReason::UnknownTexture &&
              material(unresolved, 1)->version == material(rebound, 1)->version + 1,
          "rebinding to unresolved shader after RID rebind publishes unknown-texture");
    check(m.stats().hc_shadow_mismatches == 0,
          "shader and material rebinds preserve cached/full-walk equality");
  }
}

void test_material_unresolved_default() {
  using namespace grc::rs2;
  Mirror m;
  bind_root(&m);
  m.set_hc_shadow(true);
  Mirror::ParticlesOptions options;
  options.enabled = true;
  m.set_particles(options);
  m.shader_create_from_code(0x800, shader_input(kTint), 1);
  m.material_create_from_shader(0x700, 0x800, 1);
  grc::rs::DecodedParam array;
  array.type = "array";
  array.status = "unsupported";
  array.reason = "param-type";
  array.array_form = true;
  array.array_type = "int32";
  array.array_n = 2;
  array.array_f = {1, 0};
  m.material_set_param(0x700, "flags", array, 1);
  m.shader_set_default_texture_parameter(0x800, "paints", 0x900, 0, 1);
  auto before = m.snapshot(1, 1).state;
  const auto *mat = material(before, 1);
  check(mat && mat->status == MaterialStatus::Unsupported && mat->has_reason &&
            mat->reason == MaterialReason::UnknownTexture,
        "an unresolved default reports unknown-texture");
  m.shader_set_default_texture_parameter(0x800, "paints", 0, 0, 2);
  auto after = m.snapshot(2, 2).state;
  mat = material(after, 1);
  check(mat && mat->status == MaterialStatus::Ok && !mat->has_reason,
        "clearing the unresolved default restores the material");
  before.version = after.version = ProtocolVersion::V24;
  check(encode_transaction(make_full(resolve(before, make_patch(before, after)))) ==
            encode_transaction(make_full(after)),
        "an unresolved default and its removal agree in full and patch encoding");
  check(m.stats().hc_shadow_mismatches == 0, "the cached material equals the full walk");
}

// canvas2d: the table of globals a snapshot carries: its values and order, the samplers that name
// the texture table, and that an `ok` shader finds every global it reads in the same snapshot.
void test_published_globals() {
  using grc::rs::GlobalShaderCall;
  using grc::rs::GlobalType;
  using grc::rs::GlobalValue;
  using grc::rs2::ShaderStatus;
  using grc::rs2::VariantType;
  const auto number = [](double d) {
    GlobalValue v;
    v.kind = GlobalValue::Kind::Float;
    v.d = d;
    return v;
  };
  const auto texture = [](std::uint64_t rid) {
    GlobalValue v;
    v.kind = rid != 0 ? GlobalValue::Kind::Rid : GlobalValue::Kind::Nil;
    v.rid = rid;
    return v;
  };
  const auto add = [](Mirror &m, const char *name, GlobalType type, const GlobalValue &v) {
    m.global_shader_call({GlobalShaderCall::Remove, name, 0, GlobalValue{}});
    m.global_shader_call({GlobalShaderCall::Add, name, static_cast<std::int32_t>(type), v});
  };
  const auto set = [](Mirror &m, const char *name, const GlobalValue &v,
                      GlobalShaderCall call = GlobalShaderCall::Set) {
    m.global_shader_call({call, name, 0, v});
  };
  const auto listed = [](const Snapshot &s) {
    std::string out;
    if (s.globals) {
      for (const auto &g : *s.globals) out += g.name + " ";
    }
    return out;
  };
  const auto find = [](const Snapshot &s, const char *name) -> const grc::rs2::Param * {
    if (s.globals) {
      for (const auto &g : *s.globals) {
        if (g.name == name) return &g;
      }
    }
    return nullptr;
  };
  std::uint64_t seq = 0;
  const auto take = [&seq](Mirror &m) {
    ++seq;
    return m.snapshot(seq, seq).state;
  };

  Mirror m;
  bind_root(&m);
  m.set_canvas2d(true);
  m.set_hc_shadow(true);
  check(!take(m).globals, "no global: no table");
  // U+10000 sorts below U+E000 in UTF-16, though its bytes are greater.
  add(m, "\xee\x80\x80", GlobalType::Float, number(1.0));
  add(m, "\xf0\x90\x80\x80", GlobalType::Float, number(2.0));
  add(m, "wind", GlobalType::Float, number(std::numeric_limits<double>::quiet_NaN()));
  const Snapshot first = take(m);
  check(listed(first) == "wind \xf0\x90\x80\x80 \xee\x80\x80 ", "the table is in the engine's name order");
  set(m, "wind", number(std::numeric_limits<double>::quiet_NaN()));
  check(take(m).globals == first.globals, "a set to the same bits keeps the table");
  set(m, "wind", number(0.5), GlobalShaderCall::SetOverride);
  const Snapshot overridden = take(m);
  check(find(overridden, "wind") && find(overridden, "wind")->floats == std::vector<double>{0.5},
        "the table holds the value that shaders see");
  set(m, "wind", number(0.75));
  check(take(m).globals == overridden.globals, "a set under an override keeps the table");
  const std::uint64_t settled = m.epoch();
  set(m, "wind", number(0.75));
  m.service_globals();
  check(m.epoch() == settled, "a set that shows nothing new moves no epoch");
  set(m, "wind", number(0.25), GlobalShaderCall::SetOverride);
  m.service_globals();
  const std::uint64_t moved = m.epoch();
  check(moved > settled, "a new value moves the epoch before any snapshot");
  take(m);
  check(m.epoch() == moved, "and the snapshot moves it no further");

  // A sampler over a texture that no table holds is left out, and its shader is refused.
  grc::rs::ShaderCodeInput code = shader_input(kTint, "unsupported", "shader-global-uniform");
  code.copy.uses = {"global_uniform"};
  code.copy.globals = {{"sampler2D", "noise"}};
  m.shader_create_from_code(0x800, code, 1);
  // Whether shader 1 is ok, after checking that an ok one finds its global in the same snapshot.
  const auto judge = [&](bool ok, std::uint32_t tex, const char *what) {
    const Snapshot s = take(m);
    const auto *sh = shader(s, 1);
    const grc::rs2::Param *noise = find(s, "noise");
    check(sh && (sh->status == ShaderStatus::Ok) == ok, what);
    check(!ok || noise != nullptr, what);
    check(tex == 0 ? noise == nullptr || !noise->has_tex
                   : noise && noise->type == VariantType::Rid && noise->has_tex && noise->tex == tex &&
                         s.textures.index_of(tex) < s.textures.size(),
          what);
    return sh ? sh->version : 0;
  };
  add(m, "noise", GlobalType::Sampler2d, texture(0x500));
  const std::uint64_t refused = judge(false, 0, "a sampler over no texture of the table: left out");
  m.texture_2d_placeholder_create(0x500, 2);
  const std::uint64_t arrived = judge(true, 1, "the texture arrives: the global and the shader follow");
  check(arrived > refused, "the shader takes a new version");
  set(m, "noise", texture(0));
  judge(true, 0, "no texture: nil, and the shader stays ok");
  check(find(take(m), "noise") && find(take(m), "noise")->type == VariantType::Nil,
        "a sampler without a texture is nil");
  set(m, "noise", texture(0x500));
  judge(true, 1, "the texture again");
  m.free_rid(0x500, 3);
  judge(false, 0, "a freed texture: the global is left out, not nil");
  m.texture_2d_placeholder_create(0x500, 3);
  judge(false, 0, "the engine's global still holds the freed one, whatever the table holds");

  // texture_replace frees the by-texture, with a known target or none.
  set(m, "noise", texture(0x501));
  m.texture_2d_placeholder_create(0x501, 4);
  m.texture_2d_placeholder_create(0x502, 4);
  judge(true, 3, "a set names another texture");
  m.texture_replace(0x502, 0x501, 4);
  judge(false, 0, "a texture consumed by a replace: left out");
  m.texture_2d_placeholder_create(0x501, 4);
  judge(false, 0, "and it stays out");
  set(m, "noise", texture(0x503));
  m.texture_replace(0x599, 0x503, 5);
  m.texture_2d_placeholder_create(0x503, 5);
  judge(false, 0, "consumed by a replace of unknown textures: left out");
  set(m, "noise", texture(0x502));
  judge(true, 4, "a replace's target keeps its RID");
  // A free made while the mirror does not stream.
  m.forget_freed_rid(0x502);
  judge(false, 0, "a free made in standby: left out");

  set(m, "noise", texture(0x504));
  m.texture_2d_placeholder_create(0x504, 6);
  judge(true, 7, "set again");
  m.reset();
  bind_root(&m);
  m.shader_create_from_code(0x800, code, 7);
  judge(false, 0, "after a reset the table is judged against the new textures");
  m.texture_2d_placeholder_create(0x504, 8);
  judge(true, 1, "and follows them");
  check(listed(take(m)) == "noise wind \xf0\x90\x80\x80 \xee\x80\x80 ",
        "the globals outlive a session");
  check(m.stats().hc_shadow_mismatches == 0, "the cached tables equal the full walk");

  Mirror off;
  bind_root(&off);
  add(off, "wind", GlobalType::Float, number(1.0));
  check(!take(off).globals, "without canvas2d there is no table");

  // A project sampler that was not loaded at the statement is unknown until a call sets it.
  Mirror late;
  bind_root(&late);
  late.set_canvas2d(true);
  check(late.state_project_globals(
            {{"noise", static_cast<std::int32_t>(GlobalType::Sampler2d), grc::rs::GlobalValue()}}),
        "the project's statement");
  late.shader_create_from_code(0x800, code, 1);
  late.texture_2d_placeholder_create(0x500, 1);
  const Snapshot before = take(late);
  check(!before.globals && shader(before, 1)->status == ShaderStatus::Unsupported,
        "a sampler not loaded is left out, and its shader refused");
  set(late, "noise", texture(0x500));
  const Snapshot found = take(late);
  check(find(found, "noise") && find(found, "noise")->tex == 1 &&
            shader(found, 1)->status == ShaderStatus::Ok,
        "set: published, and the shader follows");
}

// canvas2d: a shader refused for its global uniforms alone is ok while the host knows every one of
// them with the declared type, and it and its materials change version when that changes.
void test_shader_globals() {
  using grc::rs::GlobalShaderCall;
  using grc::rs::GlobalType;
  using grc::rs2::ShaderReason;
  using grc::rs2::ShaderStatus;
  const auto input = [](const std::vector<grc::rs::ShaderGlobal> &globals,
                        const char *reason = "shader-global-uniform") {
    grc::rs::ShaderCodeInput code = shader_input(kTint, "unsupported", reason);
    code.copy.uses = {"global_uniform"};
    code.copy.globals = globals;
    return code;
  };
  const auto call = [](Mirror &m, GlobalShaderCall kind, const char *name,
                       GlobalType type = GlobalType::Float) {
    grc::rs::GlobalValue value;
    value.kind = grc::rs::GlobalValue::Kind::Float;
    value.d = 1.0;
    m.global_shader_call({kind, name, static_cast<std::int32_t>(type), value});
  };
  Mirror m;
  bind_root(&m);
  m.set_canvas2d(true);
  m.set_hc_shadow(true);
  m.shader_create_from_code(0x800, input({{"float", "wind"}, {"vec4", "tint"}}), 1);
  m.material_create_from_shader(0x700, 0x800, 1);
  m.canvas_item_create(0x100, 1);
  m.set_parent(0x100, kRootCanvas, 1);
  m.set_material(0x100, 0x700, 1);
  std::uint64_t seq = 1;
  std::uint64_t shader_version = 0;
  std::uint64_t material_version = 0;
  // Whether shader 1 has `status`/`reason` now, and whether both versions moved since last asked.
  const auto judge = [&](ShaderStatus status, ShaderReason reason, bool moved, const char *what) {
    const Snapshot s = m.snapshot(seq, seq).state;
    ++seq;
    const auto *sh = shader(s, 1);
    const auto *mat = material(s, 1);
    const bool refused = status == ShaderStatus::Unsupported;
    check(sh && sh->status == status && sh->has_reason == refused &&
              (!refused || sh->reason == reason),
          what);
    check(sh && mat && (sh->version > shader_version) == moved &&
              (mat->version > material_version) == moved,
          what);
    check(has_entry(s, 1, "canvas_item_set_material",
                    UnsupportedReason::UnsupportedMaterial) == refused,
          what);
    if (sh && mat) {
      shader_version = sh->version;
      material_version = mat->version;
    }
  };
  const auto refused = ShaderStatus::Unsupported;
  const auto global = ShaderReason::ShaderGlobalUniform;
  judge(refused, global, true, "no global known: refused");
  call(m, GlobalShaderCall::Remove, "wind");
  call(m, GlobalShaderCall::Add, "wind");
  judge(refused, global, false, "one of two globals known: still refused, unchanged");
  call(m, GlobalShaderCall::Remove, "tint");
  call(m, GlobalShaderCall::Add, "tint", GlobalType::Vec3);
  judge(refused, global, false, "the other with another type than the shader declares");
  call(m, GlobalShaderCall::Remove, "tint");
  call(m, GlobalShaderCall::Add, "tint", GlobalType::Color);
  judge(ShaderStatus::Ok, global, true, "a color global is read as vec4: ok");
  check(m.global_shader_value("tint").has_value(), "and its value is known");
  call(m, GlobalShaderCall::Set, "wind");
  call(m, GlobalShaderCall::SetOverride, "wind");
  judge(ShaderStatus::Ok, global, false, "a set and an override move no shader");
  call(m, GlobalShaderCall::Remove, "wind");
  judge(refused, global, true, "a removed global: refused again");
  call(m, GlobalShaderCall::Add, "wind");
  judge(ShaderStatus::Ok, global, true, "added again: ok again");

  // A shader created when its globals are already known, and the refusals that stay.
  m.shader_create_from_code(0x801, input({{"float", "wind"}}), 2);
  m.shader_create_from_code(0x802, input({{"float", "wind"}}, "shader-time"), 2);
  grc::rs::ShaderCodeInput spatial = input({{"float", "wind"}});
  spatial.copy.mode = "spatial";
  m.shader_create_from_code(0x803, spatial, 2);
  grc::rs::ShaderCodeInput unread = input({{"float", "wind"}});
  unread.copy.globals_parsed = false;
  m.shader_create_from_code(0x804, unread, 2);
  const Snapshot later = m.snapshot(seq, seq).state;
  check(shader(later, 2) && shader(later, 2)->status == ShaderStatus::Ok,
        "a new shader over known globals is ok");
  check(shader(later, 3) && shader(later, 3)->reason == ShaderReason::ShaderTime &&
            shader(later, 3)->status == refused,
        "a shader refused for TIME keeps that reason");
  check(shader(later, 4) && shader(later, 4)->reason == ShaderReason::ShaderMode &&
            shader(later, 4)->status == refused,
        "a spatial one is refused for its mode");
  check(shader(later, 5) && shader(later, 5)->reason == global && shader(later, 5)->status == refused,
        "one with an unread declaration stays refused");
  check(m.stats().hc_shadow_mismatches == 0, "the cached tables equal the full walk");

  m.reset();
  bind_root(&m);
  m.set_canvas2d(true);
  m.shader_create_from_code(0x800, input({{"float", "wind"}}), 1);
  check(shader(m.snapshot(1, 1).state, 1)->status == ShaderStatus::Ok, "globals outlive a session");

  Mirror off;
  bind_root(&off);
  call(off, GlobalShaderCall::Remove, "wind");
  call(off, GlobalShaderCall::Add, "wind");
  off.shader_create_from_code(0x800, input({{"float", "wind"}}), 1);
  check(shader(off.snapshot(1, 1).state, 1)->reason == global &&
            shader(off.snapshot(1, 1).state, 1)->status == refused,
        "without canvas2d the refusal stays");

  Mirror stated;
  bind_root(&stated);
  stated.set_canvas2d(true);
  stated.shader_create_from_code(0x800, input({{"float", "wind"}}), 1);
  grc::rs::GlobalValue value;
  value.kind = grc::rs::GlobalValue::Kind::Float;
  check(stated.state_project_globals(
            {{"wind", static_cast<std::int32_t>(GlobalType::Float), value}}) &&
            shader(stated.snapshot(1, 1).state, 1)->status == ShaderStatus::Ok,
        "the loader's statement makes a project global known");
}

void test_material_items_and_derived_entries() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);  // 1: parent with the material
  m.canvas_item_create(101, 1);  // 2: child, use_parent_material
  m.canvas_item_create(102, 1);  // 3: unknown material
  m.canvas_item_create(103, 1);  // 4: instance params
  m.set_parent(100, kRootCanvas, 1);
  m.set_parent(101, 100, 1);
  m.set_parent(102, kRootCanvas, 1);
  m.set_parent(103, kRootCanvas, 1);
  m.set_draw_index(102, 1, 1);
  m.set_draw_index(103, 2, 1);
  m.shader_create_from_code(0x800, shader_input(kTint, "unsupported", "shader-time"), 1);
  m.material_create_from_shader(0x700, 0x800, 1);
  m.set_material(100, 0x700, 1);
  m.set_use_parent_material(101, true, 1);
  m.set_material(102, 0x777, 1);
  m.set_instance_shader_parameter(103, "inst_color", scalar("color", {0.2, 0.8, 0.4, 1}), 1);
  grc::rs::DecodedParam str;
  str.type = "string";
  str.status = "unsupported";
  str.reason = "param-type";
  m.set_instance_shader_parameter(103, "label", str, 1);
  m.set_instance_shader_parameter(103, "unset", scalar("nil", {}), 1);
  grc::rs::Captured cap = m.snapshot(1, 1);
  const Snapshot &s = cap.state;
  check(shader(s, 1) != nullptr && shader(s, 1)->status == grc::rs2::ShaderStatus::Unsupported &&
            shader(s, 1)->reason == grc::rs2::ShaderReason::ShaderTime &&
            shader(s, 1)->has_hash,
        "a shader-time shader is unsupported but keeps its hash");
  check(cap.payloads.empty(), "an unsupported shader's payload is not carried");
  check(has_entry(s, 1, "canvas_item_set_material", UnsupportedReason::UnsupportedMaterial),
        "the item naming the unsupported shader's material: unsupported-material");
  check(has_entry(s, 2, "canvas_item_set_material", UnsupportedReason::UnsupportedMaterial) &&
            !item(s, 2)->has_material && item(s, 2)->use_parent_material,
        "its use_parent_material child (own material null): unsupported-material (D9 effective)");
  check(has_entry(s, 3, "canvas_item_set_material", UnsupportedReason::UnknownMaterial) &&
            !item(s, 3)->has_material,
        "an unknown material RID: material null plus unknown-material");
  const auto *four = item(s, 4);
  check(has_entry(s, 4, "canvas_item_set_instance_shader_parameter", UnsupportedReason::ParamType) &&
            four->instance_params.size() == 2 && four->instance_params[0].name == "inst_color" &&
            four->instance_params[1].name == "unset" &&
            four->instance_params[1].type == grc::rs2::VariantType::Nil &&
            four->content_version == grc::rs::command_list_digest({}),
        "instance params: supported ones carried sorted, NIL kept as nil, a param-type entry");
  check(s.unsupported.size() == 4, "exactly four item-level entries");
  // The child stops inheriting: its entry leaves.
  m.set_use_parent_material(101, false, 2);
  check(!has_entry(m.snapshot(2, 2).state, 2, "canvas_item_set_material",
                   UnsupportedReason::UnsupportedMaterial),
        "use_parent_material off: the child's effective material is its own (null)");
}

void test_canvas_modulate_and_light() {
  Mirror m;
  bind_root(&m);
  m.canvas_set_modulate(kRootCanvas, Color4{1, 1, 0, 1}, 2);
  Snapshot s = m.snapshot(2, 2).state;
  check(s.canvases[0].modulate == Color4({1, 1, 0, 1}), "canvas_set_modulate: the canvas field");
  m.canvas_light_attach_to_canvas(0x900, 0, 3);
  check(m.snapshot(3, 3).state.unsupported.empty(), "a light attached to RID() is not typed");
  m.canvas_light_attach_to_canvas(0x900, kRootCanvas, 3);
  m.canvas_light_attach_to_canvas(0x901, kRootCanvas, 3);
  s = m.snapshot(3, 3).state;
  check(s.unsupported.size() == 1 && !s.unsupported[0].has_item &&
            s.unsupported[0].op == "canvas_light_attach_to_canvas" &&
            s.unsupported[0].reason == UnsupportedReason::CanvasLight,
        "a light on a canvas: one sticky session-level canvas-light entry");
  m.canvas_set_modulate(0x4444, Color4{0, 1, 1, 1}, 4);
  s = m.snapshot(4, 4).state;
  check(s.failures.size() == 1 && s.failures[0].reason == FailureReason::PreExistingObject,
        "an unknown canvas RID follows the unknown-RID rule");
}

// attach resets the stacking, removal detaches but keeps the items,
// a tie between two attached canvases is derived per snapshot, and the patch carries exactly the
// one changed canvas.
void test_canvas_layers() {
  Mirror m;
  bind_root(&m);
  m.canvas_create(300, 1);  // canvas 2
  m.canvas_create(301, 1);  // canvas 3
  m.canvas_item_create(110, 1);
  m.set_parent(110, 300, 1);
  m.viewport_attach_canvas(kRootViewport, 300, 1);
  m.viewport_set_canvas_stacking(kRootViewport, 300, 1, 0, 1);
  Snapshot s1 = m.snapshot(1, 1).state;
  check(s1.unsupported.empty(), "a stacked layer attached in the same frame: no tie, no entry");
  check(canvas(s1, 2)->attached && canvas(s1, 2)->layer == 1 && canvas(s1, 2)->sublayer == 0 &&
            canvas(s1, 3)->layer == 0 && !canvas(s1, 3)->attached,
        "layer 1 on the attached canvas; the unattached one keeps (0,0)");
  // Layer change only: the patch carries exactly that canvas.
  m.viewport_set_canvas_stacking(kRootViewport, 300, -1, 0, 2);
  Snapshot s2 = m.snapshot(2, 2).state;
  const grc::rs2::Transaction patch = grc::rs2::make_patch(s1, s2);
  check(patch.canvases.size() == 1 && patch.canvases[0].id == 2 && patch.canvases[0].layer == -1,
        "a layer change patches exactly one canvas entry");
  // Removal: attached false, items kept.
  m.viewport_remove_canvas(kRootViewport, 300, 3);
  Snapshot s3 = m.snapshot(3, 3).state;
  check(!canvas(s3, 2)->attached && canvas(s3, 2)->items == std::vector<uint32_t>{1} &&
            canvas(s3, 2)->layer == -1,
        "removal: attached false, items and stacking kept");
  // Re-attach resets the stacking to (0,0) -> tie with the root until set; a third canvas at the
  // same key ties too.
  m.viewport_attach_canvas(kRootViewport, 300, 4);
  Snapshot s4 = m.snapshot(4, 4).state;
  check(canvas(s4, 2)->attached && canvas(s4, 2)->layer == 0 && s4.unsupported.size() == 1 &&
            s4.unsupported[0].reason == UnsupportedReason::CanvasStackingTie,
        "re-attach resets to (0,0): a tie with the root canvas");
  m.viewport_set_canvas_stacking(kRootViewport, 300, 2, 0, 4);
  m.viewport_attach_canvas(kRootViewport, 301, 4);
  m.viewport_set_canvas_stacking(kRootViewport, 301, 2, 0, 4);
  s4 = m.snapshot(4, 4).state;
  check(s4.unsupported.size() == 1 && s4.unsupported[0].op == "viewport_set_canvas_stacking",
        "two attached layers at (2,0): one canvas-stacking-tie entry");
  m.viewport_set_canvas_stacking(kRootViewport, 301, 2, 1, 5);
  check(m.snapshot(5, 5).state.unsupported.empty(), "a distinct sublayer resolves the tie");
  // Non-root viewport stacking is non-root-viewport and changes nothing.
  m.viewport_set_canvas_stacking(0x9999, 301, 7, 7, 6);
  m.viewport_remove_canvas(0x9999, 301, 6);
  Snapshot s6 = m.snapshot(6, 6).state;
  check(canvas(s6, 3)->layer == 2 && canvas(s6, 3)->attached && s6.unsupported.size() == 2 &&
            s6.unsupported[0].reason == UnsupportedReason::NonRootViewport &&
            s6.unsupported[1].op == "viewport_remove_canvas",
        "stacking / removal on a non-root viewport: non-root-viewport, mirror unchanged");
  // omit-op drops the stacking tap.
  Mirror o;
  bind_root(&o);
  o.set_omit_op("viewport_set_canvas_stacking", 2);
  o.canvas_create(300, 1);
  o.viewport_attach_canvas(kRootViewport, 300, 1);
  o.viewport_set_canvas_stacking(kRootViewport, 300, 1, 0, 1);
  o.viewport_set_canvas_stacking(kRootViewport, 300, 5, 0, 2);
  check(canvas(o.snapshot(2, 2).state, 2)->layer == 1, "omit-op viewport_set_canvas_stacking");
}

// G6b (Q3b, D17): the sticky repeat/follow entries, the non-sticky global canvas transform, and
// snap-2d, in their documented order.
void test_canvas_session_entries() {
  Mirror m;
  bind_root(&m);
  m.set_global_canvas_reference({0.5f, 0, 0, 0.5f, 0, 0});
  m.viewport_set_global_canvas_transform(kRootViewport, {0.5f, 0, 0, 0.5f, 0, 0}, 1);
  check(m.snapshot(1, 1).state.unsupported.empty(),
        "a global canvas transform equal to the reference is not typed");
  m.canvas_set_parent(300, 0, 1);
  check(m.snapshot(1, 1).state.unsupported.empty(), "a RID() parent is not typed");
  m.canvas_set_parent(300, 0x7777, 2);
  m.viewport_set_global_canvas_transform(kRootViewport, {0.5f, 0, 0, 0.5f, 8, 4}, 2);
  m.set_snap_2d(false, true);
  Snapshot s = m.snapshot(2, 2).state;
  check(s.unsupported.size() == 3, "three session-level entries");
  if (s.unsupported.size() == 3) {
    check(s.unsupported[0].reason == UnsupportedReason::Snap2d &&
              s.unsupported[0].op == "viewport_set_snap_2d_vertices_to_pixel",
          "snap-2d first, named after the vertices setter when only that flag is set");
    check(s.unsupported[1].reason == UnsupportedReason::CanvasFollowViewport &&
              s.unsupported[1].op == "canvas_set_parent",
          "then canvas-follow-viewport");
    check(s.unsupported[2].reason == UnsupportedReason::GlobalCanvasTransform,
          "then global-canvas-transform while it differs");
  }
  const Xform resized{0.5f, 0, 0, 0.5f, 8, 4};
  m.set_global_canvas_reference(resized);
  check(m.snapshot(3, 3).state.unsupported.size() == 2,
        "rebasing clears global-canvas-transform and preserves sticky entries");
  m.viewport_set_global_canvas_transform(kRootViewport, {0.5f, 0, 0, 0.5f, 0, 0}, 3);
  check(m.snapshot(3, 3).state.unsupported.size() == 3,
        "global-canvas-transform compares later changes with the refreshed reference");
  m.viewport_set_global_canvas_transform(kRootViewport, resized, 3);
  m.set_snap_2d(true, true);
  s = m.snapshot(3, 3).state;
  check(s.unsupported.size() == 2 &&
            s.unsupported[0].op == "viewport_set_snap_2d_transforms_to_pixel",
        "global-canvas-transform leaves once equal again; sticky ones stay; snap names transforms");
  m.viewport_set_global_canvas_transform(0x9999, {1, 0, 0, 1, 0, 0}, 4);
  s = m.snapshot(4, 4).state;
  check(s.unsupported.size() == 3 && s.unsupported[2].reason == UnsupportedReason::NonRootViewport,
        "a non-root viewport's global transform is non-root-viewport");
  m.reset();
  check(m.snapshot(5, 5).state.unsupported.empty(), "reset clears snap, the reference and stickies");
}

void test_static_textures() {
  namespace stills = grc::rs::stills;
  using grc::rs2::ShaderPolicy;
  using Options = grc::rs::capture::Value::Object;
  constexpr auto strict = ShaderPolicy::ParametersOnly;
  Mirror m;
  bind_root(&m);
  m.set_shader_policy(strict);
  stills::Registry registry;
  const Options request{{"object_id", 100}, {"material_id", -700}, {"texture_id", -501},
                        {"x", 1}, {"y", 2}, {"width", 40}, {"height", 50},
                        {"opacity_param", "amount"}, {"opacity_min", 0.125}, {"opacity_full", 0.5}};
  const auto bind = [](stills::Binding &b) {
    b.item_rid = b.object;
    b.material_rid = 700;
    b.shader_rid = 800;
    b.texture_rid = b.texture ? 501 : 0;
    return true;
  };
  const auto resolve = [&](const stills::Binding &b) { return m.static_texture_ids(b); };
  for (auto policy : {ShaderPolicy::Source, ShaderPolicy::Params, ShaderPolicy::Exclude}) {
    check(registry.set(policy, request, bind) == 3, "only strict arms accept stills");
  }
  Options bad = request;
  bad["opacity_full"] = 0;
  check(registry.set(strict, bad, bind) == 31, "invalid opacity range rejected");
  check(registry.set(strict, request, bind) == 0, "bind before publication");
  Snapshot empty;
  registry.project(strict, empty, resolve);
  grc::rs::PayloadPtr a, b;
  const auto input = rgba8_copy(4, 4, fill(4, 4, 10), &a);
  const auto output = rgba8_copy(4, 4, fill(4, 4, 99), &b);
  m.texture_2d_create(500, input, a, 1);
  m.texture_2d_create(501, output, b, 1);
  m.shader_create_from_code(800, shader_input(kTint, "unsupported", "shader-time"), 1);
  m.material_create_from_shader(700, 800, 1);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.set_material(100, 700, 1);
  m.set_modulate(100, kGreen, 1);
  m.add_texture_rect(100, kRect, 500, false, {1, 0, 0, 0.5f}, false, 1);
  m.canvas_item_create(101, 1);
  m.set_parent(101, 100, 1);
  const auto project = [&](int frame) {
    auto snapshot = m.snapshot(frame, frame);
    registry.project(strict, snapshot.state, resolve);
    return snapshot;
  };
  auto missing = project(1);
  const auto &hidden = missing.state.items.front();
  check(hidden.commands.empty() && hidden.children == ids({2}) &&
            hidden.content_version == grc::rs::command_list_digest({}), "missing parameter hides own draw only");
  int frame = 1;
  for (double value : {0.124, 0.125, 0.25, 0.5, 1.0}) {
    ++frame;
    m.material_set_param(700, "amount", scalar("float", {value}), frame);
    auto capture = m.snapshot(frame, frame);
    auto snapshot = capture.state;
    registry.project(ShaderPolicy::Params, snapshot, resolve);
    const auto &ordinary = capture.state.items.front();
    check(snapshot.items.front().commands.shares(ordinary.commands), "legacy snapshot unchanged");
    registry.project(strict, snapshot, resolve);
    const auto &row = snapshot.items.front();
    check(row.modulate == kGreen && row.children == ids({2}) && ordinary.commands.front().tex == 1 &&
              capture.payloads.count(output.hash) && capture.payloads.size() == 2 &&
              row.content_version == grc::rs::command_list_digest(row.commands.vector()) &&
              row.content_version != ordinary.content_version, "projection preserves tree, mirror and payloads");
    if (value < 0.125) check(row.commands.empty(), "below threshold");
    else check(row.commands.size() == 1 && row.commands.front().tex == 2 &&
                   row.commands.front().rect == Rect4{1, 2, 40, 50} &&
                   row.commands.front().modulate == Color4{1, 0, 0, static_cast<float>(std::min(0.5, value))},
               "threshold, tween and clamped opacity scale the original draw");
  }
  // A layered update marks the input unsupported. Only the projected
  // command loses its diagnostic, even if another item shares that image.
  m.add_texture_rect(101, kRect, 500, false, kGreen, false, 7);
  m.texture_2d_update(500, input, a, 1, 7);
  auto unsupported = m.snapshot(7, 7).state;
  const auto reports_input = [](const Snapshot &state, std::uint32_t id) {
    return has_entry(state, id, "canvas_item_add_texture_rect", UnsupportedReason::UnsupportedTexture);
  };
  const auto original_count = item_entries(unsupported).size();
  check(reports_input(unsupported, 1) && reports_input(unsupported, 2),
        "both draws report the unsupported input");
  registry.project(strict, unsupported, resolve);
  check(!reports_input(unsupported, 1) && reports_input(unsupported, 2) &&
            item_entries(unsupported).size() + 1 == original_count,
        "only the remaining unsupported draw is reported");
  auto hidden_input = m.snapshot(7, 7).state;
  registry.project(strict, hidden_input, [&](const stills::Binding &binding) {
    auto ids = resolve(binding);
    ids.texture = 0;
    return ids;
  });
  check(hidden_input.items.front().commands.empty() &&
            item_entries(hidden_input) == item_entries(unsupported),
        "missing replacement also removes only its own diagnostic");
  m.texture_2d_update(500, input, a, 0, 7);
  auto recovered = project(7);
  check(!reports_input(recovered.state, 1) && !reports_input(recovered.state, 2),
        "recovered source has no stale texture diagnostic");
  Options omit = request;
  omit["texture_id"] = 0;
  check(registry.set(strict, omit, bind) == 0 && project(7).state.items.front().commands.empty(),
        "explicit absent image never exposes raw texture");
  check(registry.set(strict, {{"object_id", 100}}, bind) == 0 &&
            project(8).state.items.front().commands.front().tex == 1, "unregister restores normal capture");
  registry.set(strict, request, bind);
  m.free_rid(501, 9);
  auto lost = project(9);
  check(lost.state.items.front().commands.empty() && !lost.payloads.count(output.hash),
        "freed image neither drawn nor retained");
  m.shader_create_from_code(801, shader_input(kTint), 10);
  m.material_set_shader(700, 801, 10);
  check(project(10).state.items.front().commands.size() == 1, "different shader is untouched");
  m.material_set_shader(700, 800, 11);
  check(project(11).state.items.front().commands.size() == 1, "invalidated entry cannot return");
  registry.set(strict, request, bind);
  m.add_rect(100, kRect, kGreen, false, 12);
  check(project(12).state.items.front().commands.size() == 2, "multi-command draw untouched");
  for (int i = 1; i <= 129; ++i) {
    auto copy = request;
    copy["object_id"] = i;
    check(registry.set(strict, copy, bind) == (i <= 128 ? 0 : 44), "registration bound");
  }
  check(registry.set(strict, {}, bind) == 0 && registry.set(strict, request, bind) == 0,
        "clear releases all registrations");
}

void test_shader_policy_and_perturb() {
  using grc::rs2::ShaderSource;
  using grc::rs2::ShaderStatus;
  for (const auto policy : {grc::rs2::ShaderPolicy::Params, grc::rs2::ShaderPolicy::Exclude}) {
    Mirror m;
    bind_root(&m);
    m.set_shader_policy(policy);
    const auto tint = shader_input(kTint);
    const auto cim = shader_input(kCimAdd, "ok", "", true, "add", "normal");
    m.shader_create_from_code(0x800, tint, 1);
    m.shader_create(0x801, 1);
    m.shader_set_code(0x801, cim, 1);
    grc::rs::Captured cap = m.snapshot(1, 1);
    const auto *a = shader(cap.state, 1);
    const auto *b = shader(cap.state, 2);
    const bool params = policy == grc::rs2::ShaderPolicy::Params;
    check(a != nullptr && a->source == ShaderSource::Withheld && a->hash == tint.copy.hash &&
              a->payload_bytes == tint.bytes->size() &&
              (params ? a->status == ShaderStatus::Ok
                      : (a->status == ShaderStatus::Unsupported &&
                         a->reason == grc::rs2::ShaderReason::ShaderExcluded)),
          params ? "params: a custom shader is withheld with the hash and size it would have"
                 : "exclude: a custom shader is unsupported/shader-excluded, withheld");
    check(b != nullptr && b->source == ShaderSource::Payload && b->status == ShaderStatus::Ok &&
              cap.payloads.size() == 1 && cap.payloads.count(cim.copy.hash) == 1,
          "the builtin CanvasItemMaterial shader still travels as a payload (D4, D7)");
  }
  {
    Mirror strict;
    bind_root(&strict);
    strict.set_shader_policy(grc::rs2::ShaderPolicy::ParametersOnly);
    strict.shader_create_from_code(0x800, shader_input(kTint), 1);
    strict.shader_create(0x801, 1);
    strict.shader_set_code(0x801, shader_input(kCimAdd, "ok", "", true, "add"), 1);
    const auto cap = strict.snapshot(1, 1);
    check(cap.state.shaders.size() == 2 && cap.state.shaders[1].has_builtin &&
              cap.state.shaders[0].source == ShaderSource::Withheld &&
              cap.state.shaders[1].source == ShaderSource::Withheld && cap.payloads.empty() &&
              std::string(grc::rs2::to_wire(grc::rs2::ShaderPolicy::ParametersOnly)) == "params",
          "parametersOnly withholds custom and builtin canvas source on /24");
  }
  // perturb-shader (Q3c): from its frame, a non-builtin code with fragment() ending in } moves.
  Mirror m;
  bind_root(&m);
  m.set_perturb_shader(3);
  const auto tint = shader_input(kTint);
  m.shader_create_from_code(0x800, tint, 1);
  m.shader_create_from_code(0x802, shader_input(kCimAdd, "ok", "", true, "add"), 3);
  check(shader(m.snapshot(1, 1).state, 1)->hash == tint.copy.hash,
        "perturb-shader: code recorded before its frame never moves");
  m.shader_set_code(0x800, tint, 3);
  grc::rs::Captured cap = m.snapshot(3, 3);
  const auto *a = shader(cap.state, 1);
  const std::string expected = std::string(kTint).insert(
      std::string(kTint).rfind('}'), "\tCOLOR.rgb = vec3(1.0) - COLOR.rgb;\n");
  const auto want = grc::rs::encode_payload(expected);
  check(a != nullptr && a->hash == grc::sha256_hex(want.data(), want.size()) &&
            a->payload_bytes == want.size() && cap.payloads.count(a->hash) == 1 &&
            *cap.payloads.at(a->hash) == want,
        "perturb-shader: the inversion line before the last }, a new payload and hash");
  check(shader(cap.state, 2)->hash == shader_input(kCimAdd).copy.hash,
        "perturb-shader never touches a builtin shader");
}

void test_material_omit_op() {
  Mirror m;
  bind_root(&m);
  m.set_omit_op("material_set_shader", 2);
  m.material_create(0x700, 1);
  m.shader_create(0x800, 1);
  m.shader_set_code(0x800, shader_input(kCimAdd, "ok", "", true, "add"), 1);
  m.material_set_shader(0x700, 0x800, 1);
  m.shader_create(0x801, 2);
  m.shader_set_code(0x801, shader_input(kCimAdd, "ok", "", true, "sub"), 2);
  m.free_rid(0x800, 2);
  m.material_set_shader(0x700, 0x801, 2);  // omitted
  const Snapshot s = m.snapshot(2, 2).state;
  check(material(s, 1) != nullptr && !material(s, 1)->has_shader && material(s, 1)->version == 3,
        "omit-op material_set_shader: the old shader's free still nulls it; the new bind is lost");
}

// CG1: the two back-buffer setters. Each replaces the item's
// state whole (disabled / enable false clears it, keeping no argument), neither bumps
// content_version, canvas_item_clear keeps both, an out-of-range mode changes nothing, an unknown
// item is the unknown-RID rule, and omit-op drops the call by its RenderingServer name.
void test_backbuffer_state() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.canvas_item_create(101, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.set_parent(101, kRootCanvas, 1);
  m.set_draw_index(101, 1, 1);
  m.set_canvas_group_mode(100, 3, 10.0f, true, 10.0f, true, 1);
  m.set_copy_to_backbuffer(101, true, {-100.0f, -100.0f, 200.0f, 200.0f}, 1);
  Snapshot s = m.snapshot(1, 1).state;
  check(item(s, 1)->canvas_group.mode == grc::rs2::CanvasGroupMode::Transparent &&
            item(s, 1)->canvas_group.clear_margin == 10.0f && item(s, 1)->canvas_group.fit_empty &&
            item(s, 1)->canvas_group.fit_margin == 10.0f && item(s, 1)->canvas_group.blur_mipmaps &&
            item(s, 1)->content_version == grc::rs::command_list_digest({}),
        "set_canvas_group_mode: the whole state, content_version untouched");
  check(item(s, 2)->copy_to_backbuffer && item(s, 2)->copy_to_backbuffer_rect[2] == 200.0f &&
            item(s, 2)->content_version == grc::rs::command_list_digest({}),
        "set_copy_to_backbuffer: enabled with its rect, content_version untouched");
  m.set_canvas_group_mode(100, 4, 1.0f, false, 1.0f, false, 2);
  m.set_canvas_group_mode(100, -1, 1.0f, false, 1.0f, false, 2);
  m.clear(100, 2);
  m.clear(101, 2);
  s = m.snapshot(2, 2).state;
  check(item(s, 1)->canvas_group.mode == grc::rs2::CanvasGroupMode::Transparent &&
            item(s, 1)->canvas_group.fit_margin == 10.0f,
        "an out-of-range mode changes nothing; canvas_item_clear keeps the group");
  check(item(s, 2)->copy_to_backbuffer &&
            item(s, 1)->content_version == grc::rs::command_list_digest({}),
        "canvas_item_clear keeps the copy and the already empty command digest");
  m.set_canvas_group_mode(100, 1, 5.0f, false, 0.0f, false, 3);
  s = m.snapshot(3, 3).state;
  check(item(s, 1)->canvas_group.mode == grc::rs2::CanvasGroupMode::ClipOnly &&
            item(s, 1)->canvas_group.clear_margin == 5.0f && !item(s, 1)->canvas_group.fit_empty &&
            item(s, 1)->canvas_group.fit_margin == 0.0f && !item(s, 1)->canvas_group.blur_mipmaps,
        "a new mode replaces the whole group");
  m.set_canvas_group_mode(100, 0, 7.0f, true, 7.0f, true, 4);
  m.set_copy_to_backbuffer(101, false, {1.0f, 2.0f, 3.0f, 4.0f}, 4);
  s = m.snapshot(4, 4).state;
  const grc::rs2::CanvasGroupState none;
  check(item(s, 1)->canvas_group.mode == grc::rs2::CanvasGroupMode::Disabled &&
            item(s, 1)->canvas_group.clear_margin == none.clear_margin &&
            !item(s, 1)->canvas_group.fit_empty,
        "mode 0 clears the group, keeping none of the call's arguments");
  check(!item(s, 2)->copy_to_backbuffer && item(s, 2)->copy_to_backbuffer_rect[0] == 0.0f,
        "enable false clears the copy, keeping no rect");
  check(s.failures.empty(), "no failure from any of that");
  m.set_omit_op("canvas_item_set_canvas_group_mode", 5);
  m.set_canvas_group_mode(100, 2, 5.0f, false, 0.0f, false, 5);
  m.set_copy_to_backbuffer(101, true, {0.0f, 0.0f, 0.0f, 0.0f}, 5);
  s = m.snapshot(5, 5).state;
  check(item(s, 1)->canvas_group.mode == grc::rs2::CanvasGroupMode::Disabled &&
            item(s, 2)->copy_to_backbuffer,
        "omit-op canvas_item_set_canvas_group_mode drops only that setter");
  Mirror u;
  bind_root(&u);
  u.set_copy_to_backbuffer(0x999, true, {0.0f, 0.0f, 0.0f, 0.0f}, 1);
  check(!u.snapshot(1, 1).state.failures.empty(),
        "a copy on an item the mirror does not know is the unknown-RID rule");
}

// --- render-stream/11 (W11b, WB) --------------------------

grc::rs::Mirror::V11Options v11_options(grc::rs2::MeshDynamicMode mode, int frames = 4,
                                        uint64_t max_bytes = 65536) {
  grc::rs::Mirror::V11Options o;
  o.mesh_dynamic.mode = mode;
  o.mesh_dynamic.frames = frames;
  o.mesh_dynamic.max_bytes = max_bytes;
  return o;
}

void update_vertices(Mirror *m, uint64_t rid, float x0, uint64_t frame) {
  const auto in = mesh_input(x0);
  m->mesh_surface_update_region(rid, "mesh_surface_update_vertex_region", 0, true, whole(in), frame);
}

// auto: the second change frame within K frames promotes; the creation frame and a byte-equal
// update are no change; a dynamic mesh stays dynamic; its body is the payload past header + meta.
void test_v11_mesh_classification() {
  using grc::rs2::MeshDynamicMode;
  Mirror m;
  bind_root(&m);
  m.set_v11(v11_options(MeshDynamicMode::Auto, 4));
  m.mesh_create(0x500, 1);
  m.mesh_add_surface(0x500, mesh_input(0), 1);  // the build frame: not a change
  update_vertices(&m, 0x500, 1, 1);              // still the build frame
  update_vertices(&m, 0x500, 2, 10);             // change frame 1
  update_vertices(&m, 0x500, 3, 10);             // the same frame: counted once
  check(!mesh(m.snapshot(1, 10).state, 1)->dynamic, "one change frame (10) is not dynamic");
  update_vertices(&m, 0x500, 3, 12);             // byte-equal: no change
  check(!mesh(m.snapshot(2, 12).state, 1)->dynamic, "a byte-equal update is no change");
  update_vertices(&m, 0x500, 4, 15);             // 15 - 10 > 4: a fresh first change
  check(!mesh(m.snapshot(3, 15).state, 1)->dynamic, "changes 5 frames apart stay static (K = 4)");
  update_vertices(&m, 0x500, 5, 19);             // 19 - 15 = 4 <= K
  grc::rs::Captured cap = m.snapshot(4, 19);
  const grc::rs2::MeshEntry *e = mesh(cap.state, 1);
  check(e->dynamic && e->surfaces.size() == 1 && e->surfaces[0].body != nullptr,
        "the second change within 4 frames makes it dynamic, with a body per surface");
  const auto in = mesh_input(5);
  const auto &payload = *in.bytes;
  const uint32_t meta = payload[8] | (payload[9] << 8) | (payload[10] << 16) | (payload[11] << 24);
  check(e->surfaces[0].body->size() == payload.size() - 12 - meta &&
            std::equal(e->surfaces[0].body->begin(), e->surfaces[0].body->end(),
                       payload.begin() + 12 + meta),
        "the body is the GRM1 payload without its 12-byte header and its meta");
  check(e->surfaces[0].hash == in.copy.hash && e->surfaces[0].payload_bytes == payload.size() &&
            cap.payloads.count(in.copy.hash) == 1,
        "the snapshot keeps the GRM1 hash and payload (a /10 connection on a /11 host)");
  const uint64_t serial = e->content_serial;
  check(m.snapshot(5, 20).state.meshes[0].content_serial == serial,
        "no change, no serial move");
  for (uint64_t f = 30; f < 400; f += 50) {
    update_vertices(&m, 0x500, static_cast<float>(f), f);
  }
  const grc::rs2::MeshEntry later = mesh(m.snapshot(6, 400).state, 1) != nullptr
                                        ? *mesh(m.snapshot(7, 400).state, 1)
                                        : grc::rs2::MeshEntry();
  check(later.dynamic && later.content_serial > serial,
        "a dynamic mesh is never demoted, and every change moves its serial");
  m.mesh_clear(0x500, 401);
  const grc::rs2::MeshEntry *empty = mesh(m.snapshot(8, 401).state, 1);
  check(empty != nullptr && !empty->dynamic && empty->surfaces.empty(),
        "an empty mesh carries no dynamic flag (nothing to carry)");
  m.mesh_add_surface(0x500, mesh_input(9), 401);
  check(mesh(m.snapshot(9, 401).state, 1)->dynamic, "refilled, it is dynamic again");
}

// --- lazy mesh surfaces ------------------------------------------

// The vertex-region write the hook makes: the 8*n vertex bytes of `to` at the payload's data
// offset (12 + meta + 40), the AABB untouched. `to` must outlive the call.
grc::rs::MeshRegionWrite vertex_write(const grc::rs::MeshSurfaceInput &to) {
  const auto &p = *to.bytes;
  const uint32_t meta = p[8] | (p[9] << 8) | (p[10] << 16) | (p[11] << 24);
  grc::rs::MeshRegionWrite w;
  w.offset = 12 + meta + 40;
  w.data = p.data() + w.offset;
  w.size = p.size() - w.offset;
  return w;
}

// `base`'s payload with `to`'s vertex bytes (what the engine's buffers hold after vertex_write).
std::vector<uint8_t> with_vertices(const grc::rs::MeshSurfaceInput &base,
                                   const grc::rs::MeshSurfaceInput &to) {
  std::vector<uint8_t> out(base.bytes->begin(), base.bytes->end());
  const grc::rs::MeshRegionWrite w = vertex_write(to);
  std::memcpy(out.data() + w.offset, w.data, w.size);
  return out;
}

void test_mesh_serving_owners() {
  Mirror m;
  bind_root(&m);
  const auto a = mesh_input(0);
  const auto b = mesh_input(4);
  m.set_v11(v11_options(grc::rs2::MeshDynamicMode::All, 4, vertex_write(a).size + 40));
  m.mesh_create(0x500, 1);
  m.mesh_add_surface(0x500, a, 1);
  m.mesh_create_from_surfaces(0x600, {a, b, b}, 1);
  const auto shared = m.snapshot(1, 1);
  check(mesh(shared.state, 1)->dynamic && !mesh(shared.state, 2)->dynamic &&
            shared.serving_payloads().count(a.copy.hash) == 1,
        "a static owner serves identical dynamic backing bytes");
  m.mesh_clear(0x600, 2);
  const auto dynamic = m.snapshot(2, 2);
  check(dynamic.payloads.count(a.copy.hash) == 1 &&
            dynamic.dynamic_only.count(a.copy.hash) == 1 &&
            dynamic.serving_payloads().empty() &&
            shared.serving_payloads().count(a.copy.hash) == 1,
        "losing the last static owner excludes backing only from newer snapshots");
  m.set_dynamic_hash_readers(true, false);
  const auto file = m.snapshot(3, 3);
  check(file.payloads.count(a.copy.hash) == 1 && file.dynamic_only.empty(),
        "file-only capture keeps backing without an HTTP index");
  m.set_dynamic_hash_readers(true, true);
  const auto live = m.snapshot(4, 4);
  check(live.payloads.count(a.copy.hash) == 1 && live.serving_payloads().empty(),
        "enabling HTTP rebuilds ownership for unchanged dynamic surfaces");
  m.free_rid(0x500, 5);
  const auto deleted = m.snapshot(5, 5);
  check(deleted.payloads.empty() && deleted.dynamic_only.empty() &&
            dynamic.payloads.count(a.copy.hash) == 1 && m.hc_shadow_failure().empty(),
        "free removes ownership without changing a held snapshot");
}

void test_hc3_lazy_mesh_surfaces() {
  using grc::rs2::MeshDynamicMode;
  // A /11 mirror nobody reads dynamic hashes from: keys, no SHA-256, copy-on-write payloads.
  Mirror m;
  bind_root(&m);
  m.set_v11(v11_options(MeshDynamicMode::All));
  m.set_dynamic_hash_readers(false);
  const auto a = mesh_input(0);
  const auto b = mesh_input(4);
  const auto c = mesh_input(9);
  m.mesh_create(0x500, 1);
  m.mesh_add_surface(0x500, a, 1);
  grc::rs::Captured s1 = m.snapshot(1, 1);
  const grc::rs2::MeshEntry *e = mesh(s1.state, 1);
  check(e != nullptr && e->dynamic && e->surfaces[0].hash_is_key &&
            e->surfaces[0].hash.rfind("hc3-key:", 0) == 0 && s1.keyed_surfaces,
        "HC3: a dynamic surface nobody hashes carries a capture-local key");
  check(s1.payloads.empty() && s1.names.empty() && s1.keyed_bytes == a.bytes->size() &&
            e->surfaces[0].payload_bytes == a.bytes->size() && e->surfaces[0].body != nullptr,
        "HC3: the key names nothing; payload_bytes and body as before, the bytes in keyed_bytes");
  const auto body1 = e->surfaces[0].body;
  const std::vector<uint8_t> body1_bytes = *body1;
  check(m.stats().mesh_surface_hashes == 0 && m.stats().dynamic_surface_hashes == 0,
        "HC3: no SHA-256 for it");
  const std::string key1 = e->surfaces[0].hash;
  check(s1.dynamic_only.empty() && s1.serving_payloads().empty(),
        "a private dynamic backing key stays out of the exclusion set and the serving map");
  const uint64_t serial1 = e->content_serial;
  const uint64_t changes1 = m.stats().mesh_content_changes;

  // A byte-equal region write is no change: same key, same serial, no copy.
  const grc::rs::MeshRegionWrite same = vertex_write(a);
  m.mesh_surface_update_region(0x500, "mesh_surface_update_vertex_region", 0, true, &same, 2);
  grc::rs::Captured s2 = m.snapshot(2, 2);
  e = mesh(s2.state, 1);
  check(e->version == 3 && e->content_serial == serial1 && e->surfaces[0].hash == key1 &&
            m.stats().mesh_payload_copies == 0 && m.stats().mesh_content_changes == changes1,
        "HC3: a byte-equal write moves the version only (memcmp, no copy, same key)");

  // Two writes in one frame after a publication: one copy, one change, a new key, the published
  // buffer untouched.
  const grc::rs::MeshRegionWrite wb = vertex_write(b);
  const grc::rs::MeshRegionWrite wc = vertex_write(c);
  m.mesh_surface_update_region(0x500, "mesh_surface_update_vertex_region", 0, true, &wb, 3);
  m.mesh_surface_update_region(0x500, "mesh_surface_update_attribute_region", 0, true, &wc, 3);
  check(*body1 == body1_bytes, "HC3: a published body is never written (COW)");
  grc::rs::Captured s3 = m.snapshot(3, 3);
  e = mesh(s3.state, 1);
  const std::vector<uint8_t> want_c = with_vertices(a, c);
  check(m.stats().mesh_payload_copies == 1 && e->content_serial == serial1 + 2 &&
            e->surfaces[0].hash != key1 && s3.payloads.empty(),
        "HC3: two writes in a frame: one copy, a serial move each (as before), a new key over the new bytes");
  check(std::equal(e->surfaces[0].body->begin(), e->surfaces[0].body->end(),
                   want_c.begin() + (want_c.size() - e->surfaces[0].body->size())),
        "HC3: the body is the written payload's");

  // A reader (a viewer below /11, or the hook log): the SHA-256, computed once per content.
  m.set_dynamic_hash_readers(true);
  grc::rs::Captured s4 = m.snapshot(4, 4);
  e = mesh(s4.state, 1);
  const std::string sha_c = grc::sha256_hex(want_c.data(), want_c.size());
  check(!e->surfaces[0].hash_is_key && e->surfaces[0].hash == sha_c && !s4.keyed_surfaces &&
            s4.payloads.count(sha_c) == 1 && m.stats().dynamic_surface_hashes == 1,
        "HC3: with a reader the dynamic surface carries its SHA-256");
  check(s4.dynamic_only.count(sha_c) == 1 && s4.serving_payloads().empty(),
        "a logged dynamic backing hash stays out of the serving map");
  m.snapshot(5, 5);
  check(m.stats().dynamic_surface_hashes == 1 && m.stats().mesh_surface_hashes == 1,
        "HC3: an unchanged surface is not hashed again");
  // make_patch at /11 across the reader's arrival and departure: a key against a hash of the
  // same content is no change; a real change is.
  {
    Snapshot base = s3.state;
    Snapshot cur = s4.state;
    base.version = grc::rs2::ProtocolVersion::V24;
    cur.version = grc::rs2::ProtocolVersion::V24;
    check(grc::rs2::make_patch(base, cur).meshes.empty() &&
              grc::rs2::make_patch(cur, base).meshes.empty(),
          "HC3: a keyed and a hashed snapshot of the same content patch nothing at /11");
    m.set_dynamic_hash_readers(false);
    const grc::rs::MeshRegionWrite wa = vertex_write(a);
    m.mesh_surface_update_region(0x500, "mesh_surface_update_vertex_region", 0, true, &wa, 6);
    Snapshot moved = m.snapshot(6, 6).state;
    moved.version = grc::rs2::ProtocolVersion::V24;
    check(grc::rs2::make_patch(cur, moved).meshes.size() == 1,
          "HC3: a changed dynamic mesh is patched against a hashed base");
  }

  // Static meshes (no /11): every region write of a frame is applied, the snapshot hashes once.
  Mirror st;
  bind_root(&st);
  st.set_dynamic_hash_readers(false);  // no effect below /11
  st.mesh_create(0x600, 1);
  st.mesh_add_surface(0x600, a, 1);
  st.snapshot(1, 1);
  check(st.stats().mesh_surface_hashes == 0, "HC3: the hook's creation hash is reused");
  st.mesh_surface_update_region(0x600, "mesh_surface_update_vertex_region", 0, true, &wb, 2);
  st.mesh_surface_update_region(0x600, "mesh_surface_update_vertex_region", 0, true, &wc, 2);
  grc::rs::Captured t2 = st.snapshot(2, 2);
  check(mesh(t2.state, 1)->surfaces[0].hash == sha_c && !mesh(t2.state, 1)->surfaces[0].hash_is_key &&
            st.stats().mesh_surface_hashes == 1 && st.stats().dynamic_surface_hashes == 0,
        "HC3: below /11 two writes in a frame cost one SHA-256, at the snapshot");

  // stale-dynamic hashes regardless (its patches compare them, as before HC3).
  Mirror sd;
  bind_root(&sd);
  auto o = v11_options(MeshDynamicMode::All);
  o.stale_dynamic_frame = 100;
  sd.set_v11(o);
  sd.set_dynamic_hash_readers(false);
  sd.mesh_create(0x700, 1);
  sd.mesh_add_surface(0x700, a, 1);
  check(!mesh(sd.snapshot(1, 1).state, 1)->surfaces[0].hash_is_key,
        "HC3: stale-dynamic always hashes");

  // perturb-vertex: starting at an update is a change even when its bytes are equal, and the
  // published bytes (and hash) are the perturbed copy; the true bytes are kept for the next write.
  Mirror pv;
  bind_root(&pv);
  pv.set_v11(v11_options(MeshDynamicMode::All));
  pv.set_perturb_vertex(10);
  pv.mesh_create(0x800, 1);
  pv.mesh_add_surface(0x800, a, 1);
  const uint64_t pserial = mesh(pv.snapshot(1, 1).state, 1)->content_serial;
  pv.mesh_surface_update_region(0x800, "mesh_surface_update_vertex_region", 0, true, &same, 10);
  grc::rs::Captured p2 = pv.snapshot(2, 10);
  const auto *pe = mesh(p2.state, 1);
  std::vector<uint8_t> perturbed(a.bytes->begin(), a.bytes->end());
  {
    const grc::rs::MeshRegionWrite w = vertex_write(a);
    float x = 0;
    std::memcpy(&x, perturbed.data() + w.offset, 4);
    x += 1.0f;
    std::memcpy(perturbed.data() + w.offset, &x, 4);
  }
  check(pe->content_serial == pserial + 1 &&
            pe->surfaces[0].hash == grc::sha256_hex(perturbed.data(), perturbed.size()) &&
            *p2.payloads.at(pe->surfaces[0].hash) == perturbed,
        "HC3 perturb-vertex: an equal write at the frame is a change to the perturbed copy");
  pv.mesh_surface_update_region(0x800, "mesh_surface_update_vertex_region", 0, true, &same, 11);
  check(mesh(pv.snapshot(3, 11).state, 1)->content_serial == pserial + 1,
        "HC3 perturb-vertex: once perturbed, an equal write is no change");
}

// Keyed surfaces stay out of the payload map, the name index and the inline plan, whatever happens
// to their mesh, and the transactions and record plans are the ones a hashed snapshot gives.
void test_keyed_surfaces_leave_no_names() {
  constexpr uint64_t kInlineMax = 1 << 16;
  const auto fixed = mesh_input(1000, 5);
  const uint64_t pose_bytes = mesh_input(0).bytes->size();
  Mirror hashed;
  Mirror keyed;
  Mirror switched;  // its readers come and go
  Mirror *const all[] = {&hashed, &keyed, &switched};
  for (Mirror *m : all) {
    m->set_hc_shadow(true);
    bind_root(m);
    m->set_v11(v11_options(grc::rs2::MeshDynamicMode::Auto, 4));
    m->set_inline_max(kInlineMax);
    m->mesh_create(0x500, 1);
    m->mesh_add_surface(0x500, mesh_input(0), 1);
    m->mesh_add_surface(0x500, mesh_input(50), 1);
    m->mesh_create(0x600, 1);
    m->mesh_add_surface(0x600, fixed, 1);
    m->canvas_item_create(100, 1);
    m->set_parent(100, kRootCanvas, 1);
    m->add_mesh(100, 0x500, kRootXform, kRed, 0, 1);
    m->add_mesh(100, 0x600, kRootXform, kRed, 0, 1);
  }
  std::shared_ptr<grc::rs::Captured> prev[3];
  bool bytes_same = true;
  bool plans_same = true;
  bool names_same = true;
  bool only_fixed = true;
  bool map_shared = true;
  bool sums = true;
  uint64_t f = 2;
  const auto step = [&](const std::string &what) {
    std::shared_ptr<grc::rs::Captured> now[3];
    std::vector<uint8_t> full[3];
    std::vector<uint8_t> patch[3];
    grc::rs2::InlinePolicy policy;
    policy.inline_max_bytes = kInlineMax;
    for (int i = 0; i < 3; ++i) {
      const bool readers = i == 0 || (i == 2 && (f / 5) % 2 == 0);
      all[i]->set_dynamic_hash_readers(readers);
      now[i] = std::make_shared<grc::rs::Captured>(all[i]->snapshot(f, f));
      const grc::rs::Captured &c = *now[i];
      full[i] = grc::rs2::encode_transaction(grc::rs2::make_full(c.state));
      if (prev[i] != nullptr) {
        patch[i] = grc::rs2::encode_transaction(grc::rs2::make_patch(prev[i]->state, c.state));
      }
      const auto plan = grc::rs::plan_v11_records(prev[i].get(), c, policy);
      const auto want = grc::rs::plan_v11_records(prev[0].get(), *now[0], policy);
      plans_same = plans_same && plan.records.size() == want.records.size() &&
                   plan.inline_count == want.inline_count;
      for (size_t k = 0; plans_same && k < want.records.size(); ++k) {
        plans_same = plan.records[k].hash == want.records[k].hash &&
                     c.payloads.count(want.records[k].hash) == 1;
      }
      names_same = names_same && c.names.size() == now[0]->names.size() &&
                   c.inline_count == now[0]->inline_count;
      uint64_t want_sum = 0;
      size_t want_payloads = 0;
      for (const auto &entry : c.state.meshes) {
        for (const auto &surface : entry.surfaces) {
          want_sum += surface.hash_is_key ? surface.payload_bytes : 0;
          want_payloads += surface.hash_is_key ? 0 : 1;
          only_fixed = only_fixed && c.payloads.count(surface.hash) == (surface.hash_is_key ? 0u : 1u);
        }
      }
      sums = sums && c.keyed_bytes == want_sum && c.keyed_surfaces == (want_sum != 0);
      only_fixed = only_fixed && c.payloads.size() == want_payloads;
    }
    bytes_same = bytes_same && full[0] == full[1] && full[0] == full[2] && patch[0] == patch[1] &&
                 patch[0] == patch[2];
    if (what == "pose" && prev[1]->keyed_surfaces) {
      map_shared = map_shared && now[1]->payloads.same(prev[1]->payloads);
    }
    for (int i = 0; i < 3; ++i) {
      prev[i] = now[i];
    }
    ++f;
  };
  step("start");
  for (int n = 0; n < 40; ++n) {
    for (Mirror *m : all) {
      m->mesh_surface_update_region(0x500, "mesh_surface_update_vertex_region", 0, true,
                                    whole(mesh_input(static_cast<float>(n + 1))), f);
    }
    step("pose");
  }
  check(prev[1]->keyed_surfaces && prev[1]->keyed_bytes == 2 * pose_bytes &&
            prev[1]->payloads.size() == 1 && prev[1]->payloads.count(fixed.copy.hash) == 1,
        "keyed: after 40 poses the payload map holds the static mesh alone");
  check(map_shared, "keyed: a pose leaves the shared payload map untouched");

  for (Mirror *m : all) m->mesh_clear(0x500, f);
  step("clear");
  check(prev[1]->keyed_bytes == 0 && !prev[1]->keyed_surfaces, "keyed: a cleared mesh weighs nothing");
  for (Mirror *m : all) m->mesh_add_surface(0x500, mesh_input(70), f);
  step("refill");
  check(prev[1]->keyed_bytes == pose_bytes, "keyed: a refilled mesh is still dynamic, and keyed");
  for (Mirror *m : all) {
    m->clear(100, f);
    m->free_rid(0x500, f);
  }
  step("free");
  check(prev[1]->keyed_bytes == 0 && prev[1]->payloads.size() == 1, "keyed: a freed mesh leaves nothing");
  const auto reused = mesh_input(80);
  for (Mirror *m : all) {
    m->mesh_create(0x500, f);
    m->mesh_add_surface(0x500, reused, f);
    m->add_mesh(100, 0x500, kRootXform, kRed, 0, f);
  }
  step("reuse");
  check(prev[1]->keyed_bytes == 0 && prev[1]->payloads.size() == 2 &&
            prev[1]->payloads.count(reused.copy.hash) == 1,
        "keyed: a new mesh on the same RID is static and named by its hash");

  check(only_fixed, "keyed: the map holds exactly the hashed surfaces' payloads, in every mode");
  check(sums, "keyed: keyed_bytes is the keyed surfaces' payload bytes");
  check(names_same && plans_same, "keyed: names, inline counts and record plans as with hashes");
  check(bytes_same, "keyed: full and patch transactions equal the hashed snapshots' byte for byte");
  for (Mirror *m : all) {
    check(m->hc_shadow_failure().empty(), "keyed: the full walk agrees (" + m->hc_shadow_failure() + ")");
  }
}

// An animated mesh whose hashes nobody reads changes none of the maps a snapshot shares, also next
// to a static mesh that names the same bytes. A reader brings the hashed entries and the exclusion
// set back, and its leaving takes every one of them away again.
void test_animated_mesh_changes_no_map() {
  Mirror m;
  m.set_hc_shadow(true);
  bind_root(&m);
  m.set_v11(v11_options(grc::rs2::MeshDynamicMode::Auto, 4));
  const auto fixed = mesh_input(1);  // also the animated mesh's first pose
  m.mesh_create(0x500, 1);
  m.mesh_add_surface(0x500, mesh_input(0), 1);
  m.mesh_create(0x600, 1);
  m.mesh_add_surface(0x600, fixed, 1);
  uint64_t f = 1;
  const auto pose = [&](bool readers) {
    m.set_dynamic_hash_readers(readers);
    ++f;
    m.mesh_surface_update_region(0x500, "mesh_surface_update_vertex_region", 0, true,
                                 whole(mesh_input(static_cast<float>(f - 1))), f);
    return m.snapshot(f, f);
  };
  while (f < 6) {
    pose(false);
  }
  const auto unmoved = [&](const grc::rs::Captured &a, const grc::rs::Captured &b) {
    return b.keyed_surfaces && b.payloads.same(a.payloads) && b.names.same(a.names) &&
           b.dynamic_only.empty() && b.serving_source.empty() && b.serving_map.empty() &&
           b.serving_payloads().same(b.payloads) && b.payloads.size() == 1 &&
           b.payloads.count(fixed.copy.hash) == 1;
  };
  auto before = pose(false);
  bool still = true;
  for (int n = 0; n < 20; ++n) {
    auto now = pose(false);
    still = still && unmoved(before, now) &&
            mesh(now.state, 1)->surfaces[0].hash != mesh(before.state, 1)->surfaces[0].hash;
    before = std::move(now);
  }
  check(still, "animated: a pose changes no payload, name or serving map");
  const auto read = pose(true);
  const std::string sha = mesh(read.state, 1)->surfaces[0].hash;
  check(read.payloads.count(sha) == 1 && read.dynamic_only.count(sha) == 1 &&
            read.serving_payloads().size() == 1 && read.keyed_bytes == 0,
        "animated: a hash reader brings the raw entry and its exclusion back");
  const auto left = pose(false);
  const auto after = pose(false);
  check(unmoved(left, after) && left.payloads.count(sha) == 0 && left.dynamic_only.empty(),
        "animated: the reader's entries leave with it");
  check(m.hc_shadow_failure().empty(), "animated: the full walk agrees (" + m.hc_shadow_failure() + ")");
}

void test_v11_mesh_modes() {
  using grc::rs2::MeshDynamicMode;
  {
    Mirror m;
    bind_root(&m);
    m.set_v11(v11_options(MeshDynamicMode::All));
    m.mesh_create(0x500, 1);
    check(!mesh(m.snapshot(1, 1).state, 1)->dynamic, "all: an empty mesh is not dynamic");
    m.mesh_add_surface(0x500, mesh_input(0), 1);
    check(mesh(m.snapshot(2, 1).state, 1)->dynamic, "all: dynamic at its first content");
  }
  {
    Mirror m;
    bind_root(&m);
    m.set_v11(v11_options(MeshDynamicMode::Off));
    m.mesh_create(0x500, 1);
    m.mesh_add_surface(0x500, mesh_input(0), 1);
    for (uint64_t f = 2; f < 10; ++f) {
      update_vertices(&m, 0x500, static_cast<float>(f), f);
    }
    check(!mesh(m.snapshot(1, 10).state, 1)->dynamic, "off: never dynamic");
  }
  {
    Mirror m;
    bind_root(&m);
    m.set_v11(v11_options(MeshDynamicMode::Auto, 4, 10));  // a 3-vertex body is 64 bytes
    m.mesh_create(0x500, 1);
    m.mesh_add_surface(0x500, mesh_input(0), 1);
    update_vertices(&m, 0x500, 1, 2);
    update_vertices(&m, 0x500, 2, 3);
    check(!mesh(m.snapshot(1, 3).state, 1)->dynamic, "a mesh over max_bytes stays static");
  }
  {
    Mirror m;  // stale-dynamic: the first dynamic mesh changing from frame 6 keeps its serial
    bind_root(&m);
    grc::rs::Mirror::V11Options o = v11_options(MeshDynamicMode::All);
    o.stale_dynamic_frame = 6;
    m.set_v11(o);
    m.mesh_create(0x500, 1);
    m.mesh_add_surface(0x500, mesh_input(0), 1);
    m.mesh_create(0x600, 1);
    m.mesh_add_surface(0x600, mesh_input(0), 1);
    const uint64_t s1 = mesh(m.snapshot(1, 1).state, 1)->content_serial;
    const uint64_t s2 = mesh(m.snapshot(2, 1).state, 2)->content_serial;
    update_vertices(&m, 0x500, 5, 5);
    update_vertices(&m, 0x500, 6, 6);
    update_vertices(&m, 0x600, 7, 7);
    const Snapshot snap = m.snapshot(3, 7).state;
    check(mesh(snap, 1)->content_serial == s1 + 1 && mesh(snap, 2)->content_serial == s2 + 1,
          "stale-dynamic: mesh 1 froze at its frame-6 change, mesh 2 still moves");
  }
}

// WB's stable content_version: equal command lists carry equal versions, whatever lies between.
void test_v11_stable_content_version() {
  using grc::rs2::MeshDynamicMode;
  const auto draw = [](Mirror *m, const grc::rs2::Color4 &color, uint64_t frame) {
    m->clear(100, frame);
    m->add_rect(100, kRect, color, false, frame);
  };
  Mirror m;
  bind_root(&m);
  m.set_v11(v11_options(MeshDynamicMode::Auto));
  m.canvas_item_create(100, 1);
  draw(&m, kRed, 1);
  const uint64_t red = item(m.snapshot(1, 1).state, 1)->content_version;
  check(red != 0 && red < (uint64_t{1} << 53), "a 53-bit content_version");
  draw(&m, kRed, 2);
  check(item(m.snapshot(2, 2).state, 1)->content_version == red,
        "an identical re-record keeps content_version");
  draw(&m, kGreen, 3);
  const uint64_t green = item(m.snapshot(3, 3).state, 1)->content_version;
  check(green != red, "a different list moves it");
  draw(&m, kRed, 4);
  check(item(m.snapshot(4, 4).state, 1)->content_version == red,
        "back to the first list (A-B-A): the first version again, so any base agrees");
  grc::rs2::Color4 nz = kRed;
  nz[0] = -0.0f;
  grc::rs2::Color4 pz = kRed;
  pz[0] = 0.0f;
  draw(&m, nz, 5);
  const uint64_t neg = item(m.snapshot(5, 5).state, 1)->content_version;
  draw(&m, pz, 6);
  check(item(m.snapshot(6, 6).state, 1)->content_version != neg,
        "floats compare by bit pattern (-0 and +0 differ)");

  Mirror churn;
  bind_root(&churn);
  grc::rs::Mirror::V11Options o = v11_options(MeshDynamicMode::Auto);
  o.cv_churn = true;
  churn.set_v11(o);
  churn.canvas_item_create(100, 1);
  draw(&churn, kRed, 1);
  const uint64_t a = item(churn.snapshot(1, 1).state, 1)->content_version;
  draw(&churn, kRed, 2);
  check(item(churn.snapshot(2, 2).state, 1)->content_version == a + 2,
        "cv-churn: the counter moves on every re-record");
}

// The mirror shares command lists with its snapshots. An identical re-record reuses the
// published list without hashing it again.
void test_hc2_shared_command_lists() {
  using grc::rs2::MeshDynamicMode;
  const auto draw = [](Mirror *m, const grc::rs2::Color4 &color, uint64_t frame) {
    m->clear(100, frame);
    m->add_rect(100, kRect, color, false, frame);
  };
  {
    Mirror m;
    bind_root(&m);
    m.canvas_item_create(100, 1);
    draw(&m, kRed, 1);
    const Snapshot s1 = m.snapshot(1, 1).state;
    const Snapshot s2 = m.snapshot(2, 2).state;
    check(item(s2, 1)->commands.shares(item(s1, 1)->commands),
          "share: an unchanged item's commands are one list in every snapshot");
    m.add_rect(100, kRect, kGreen, false, 3);
    const Snapshot s3 = m.snapshot(3, 3).state;
    check(item(s3, 1)->commands.size() == 2 && item(s2, 1)->commands.size() == 1 &&
              item(s1, 1)->commands.shares(item(s2, 1)->commands),
          "divergence: appending after a snapshot leaves the published list untouched");
    draw(&m, kRed, 4);
    draw(&m, kRed, 4);
    const Snapshot s4 = m.snapshot(4, 4).state;
    check(item(s4, 1)->commands.size() == 1 && item(s3, 1)->commands.size() == 2 &&
              item(s4, 1)->content_version == item(s1, 1)->content_version,
          "restoring a command list preserves the prior snapshot and recovers the original digest");
  }
  {
    Mirror m;
    bind_root(&m);
    m.set_v11(v11_options(MeshDynamicMode::Auto));
    m.canvas_item_create(100, 1);
    draw(&m, kRed, 1);
    const Snapshot s1 = m.snapshot(1, 1).state;
    check(m.stats().cv_digests == 1 && m.stats().cv_rerecords_kept == 0, "first publication: a digest");
    draw(&m, kRed, 2);
    const Snapshot s2 = m.snapshot(2, 2).state;
    check(item(s2, 1)->commands.shares(item(s1, 1)->commands) &&
              item(s2, 1)->content_version == item(s1, 1)->content_version &&
              m.stats().cv_digests == 1 && m.stats().cv_rerecords_kept == 1,
          "re-record equal: the published list and digest are kept, no new digest");
    check(grc::rs2::make_patch(s1, s2).items.empty(), "re-record equal: no patch entry");
    grc::rs2::Color4 nudged = kRed;
    nudged[2] = 1e-6f;
    draw(&m, nudged, 3);
    const Snapshot s3 = m.snapshot(3, 3).state;
    check(!item(s3, 1)->commands.shares(item(s2, 1)->commands) &&
              item(s3, 1)->commands[0].color[2] == 1e-6f &&
              item(s3, 1)->content_version != item(s2, 1)->content_version &&
              m.stats().cv_digests == 2,
          "re-record unequal (one float): the new list and a new digest");
    const grc::rs2::Transaction t = grc::rs2::make_patch(s2, s3);
    check(t.items.size() == 1 && !t.items[0].commands_null, "re-record unequal: patched with its list");
    draw(&m, kRed, 4);
    draw(&m, nudged, 4);
    const Snapshot s4 = m.snapshot(4, 4).state;
    check(item(s4, 1)->commands.shares(item(s3, 1)->commands) && m.stats().cv_rerecords_kept == 2,
          "two re-records in one frame ending equal to the published list: kept");
    draw(&m, kRed, 5);
    const Snapshot s5 = m.snapshot(5, 5).state;
    check(item(s5, 1)->content_version == item(s1, 1)->content_version && m.stats().cv_digests == 3,
          "back to the first list (A-B-A): digested again, the first version again");
  }
  {
    Mirror m;  // the rerecord-stale sabotage
    bind_root(&m);
    grc::rs::Mirror::V11Options o = v11_options(MeshDynamicMode::Auto);
    o.rerecord_stale = true;
    m.set_v11(o);
    m.canvas_item_create(100, 1);
    draw(&m, kRed, 1);
    const Snapshot s1 = m.snapshot(1, 1).state;
    draw(&m, kGreen, 2);
    const Snapshot s2 = m.snapshot(2, 2).state;
    check(item(s2, 1)->commands.shares(item(s1, 1)->commands) &&
              item(s2, 1)->commands[0].color == kRed,
          "rerecord-stale: a list differing only in floats keeps the stale one");
  }
}

// --- PM1: multimeshes -----------------------

grc::rs::Mirror::MultimeshOptions mm_options(uint64_t max_payload = 1u << 20,
                                             uint64_t stale_frame = 0) {
  grc::rs::Mirror::MultimeshOptions o;
  o.enabled = true;
  o.max_payload_bytes = max_payload;
  o.stale_buffer_frame = stale_frame;
  o.state_notes = true;
  return o;
}

const grc::rs2::MultimeshEntry *mm_entry(const Snapshot &s, uint32_t id) {
  for (const auto &m : s.multimeshes) {
    if (m.id == id) return &m;
  }
  return nullptr;
}

// A /11 mirror with item 100 (rid 100), mesh 1 (rid 0x500) and multimesh 1 (rid 0x700) allocated
// with `instances` 2d instances, colours and custom data, drawn by item 100.
void mm_scene(Mirror *m, const grc::rs::Mirror::MultimeshOptions &options = mm_options()) {
  bind_root(m);
  m->set_v11(v11_options(grc::rs2::MeshDynamicMode::Auto));
  m->set_multimesh(options);
  m->canvas_item_create(100, 1);
  m->mesh_create(0x500, 1);
  m->multimesh_create(0x700, 1);
  m->multimesh_allocate_data(0x700, 2, 0, true, true, false, 1);
  m->add_multimesh(100, 0x700, 0, 1);
}

std::vector<float> ramp(std::size_t n, float base) {
  std::vector<float> out(n);
  for (std::size_t i = 0; i < n; ++i) {
    out[i] = base + static_cast<float>(i);
  }
  return out;
}

// allocate zeros the shadow, set_buffer replaces it (an equal one changes nothing), the setters
// patch set_buffer's layout, refused calls change nothing; version and serial follow rule 2.
void test_multimesh_shadow_and_versions() {
  using grc::rs2::MultimeshStatus;
  Mirror m;
  mm_scene(&m);
  grc::rs::Captured c1 = m.snapshot(1, 1);
  const auto *e = mm_entry(c1.state, 1);
  check(e != nullptr && e->status == MultimeshStatus::Ok && e->version == 2 &&
            e->instances == 2 && e->colors && e->custom && e->visible == -1 && !e->has_mesh,
        "create (1) + allocate (2): ok, 2 instances, visible -1, no mesh");
  check(e != nullptr && e->buffer != nullptr && e->buffer->size() == 32 &&
            std::all_of(e->buffer->begin(), e->buffer->end(), [](float v) { return v == 0.0f; }),
        "allocate: a zero buffer of instances x stride (2 x 16)");
  const uint64_t serial1 = e != nullptr ? e->buffer_serial : 0;

  const std::vector<float> zeros(32, 0.0f);
  auto r = m.multimesh_set_buffer(0x700, zeros.data(), zeros.size(), 2);
  check(r.known && r.id == 1 && r.accepted && !r.changed && r.version == 2,
        "set_buffer with the shadow's own floats: accepted, nothing moves");
  const std::vector<float> b = ramp(32, 1.0f);
  r = m.multimesh_set_buffer(0x700, b.data(), b.size(), 2);
  check(r.accepted && r.changed && r.version == 3, "a new buffer: version 3");
  r = m.multimesh_set_buffer(0x700, b.data(), 31, 2);
  check(!r.accepted && !r.changed && r.version == 3, "a size-mismatched set_buffer is refused");
  grc::rs::Captured c2 = m.snapshot(2, 2);
  e = mm_entry(c2.state, 1);
  check(e != nullptr && *e->buffer == b && e->buffer_serial != serial1,
        "the shadow holds the new floats; the serial moved");
  const uint64_t serial2 = e != nullptr ? e->buffer_serial : 0;
  r = m.multimesh_set_buffer(0x700, b.data(), b.size(), 3);
  check(r.accepted && !r.changed, "the same buffer again (an idle emitter) moves nothing");
  const grc::rs::Captured c3 = m.snapshot(3, 3);
  check(mm_entry(c3.state, 1)->buffer_serial == serial2, "nor the serial");

  // Setters: GLES3's 2d layout [xx, yx, 0, ox, xy, yy, 0, oy], colour at 8, custom at 12.
  const Xform t = {1.5f, 2.5f, 3.5f, 4.5f, 5.5f, 6.5f};
  r = m.multimesh_instance_set_transform_2d(0x700, 1, t, 4);
  check(r.accepted && r.changed && r.version == 4, "set_transform_2d: version 4");
  r = m.multimesh_instance_set_transform_2d(0x700, 1, t, 4);
  check(r.accepted && !r.changed, "the same transform again changes nothing");
  check(!m.multimesh_instance_set_transform_2d(0x700, 2, t, 4).accepted,
        "an index out of range is refused");
  check(!m.multimesh_instance_set_transform(0x700, 0, {}, 4).accepted,
        "a 3d transform on a 2d multimesh is refused");
  r = m.multimesh_instance_set_color(0x700, 0, {0.1f, 0.2f, 0.3f, 0.4f}, 4);
  check(r.accepted && r.changed && r.version == 5, "set_color: version 5");
  r = m.multimesh_instance_set_custom_data(0x700, 0, {0.5f, 0.6f, 0.7f, 0.8f}, 4);
  check(r.accepted && r.changed && r.version == 6, "set_custom_data: version 6");
  const grc::rs::Captured c4 = m.snapshot(4, 4);
  e = mm_entry(c4.state, 1);
  const std::vector<float> &s = *e->buffer;
  check(s[16] == 1.5f && s[17] == 3.5f && s[18] == 0.0f && s[19] == 5.5f && s[20] == 2.5f &&
            s[21] == 4.5f && s[22] == 0.0f && s[23] == 6.5f,
        "instance 1's transform is [xx, yx, 0, ox, xy, yy, 0, oy]");
  check(s[8] == 0.1f && s[11] == 0.4f && s[12] == 0.5f && s[15] == 0.8f && s[24] == b[24],
        "instance 0's colour at 8, custom at 12; instance 1's colour untouched");

  // visible, custom AABB, mesh: new values only.
  check(!m.multimesh_set_visible_instances(0x700, 3, 5).accepted, "visible > instances refused");
  check(!m.multimesh_set_visible_instances(0x700, -2, 5).accepted, "visible < -1 refused");
  check(m.multimesh_set_visible_instances(0x700, 1, 5).changed, "visible 1 is new");
  check(!m.multimesh_set_visible_instances(0x700, 1, 5).changed, "visible 1 again is not");
  check(!m.multimesh_set_custom_aabb(0x700, {0, 0, 0, 0, 0, 0}, 5).changed,
        "the zero AABB is the current one");
  check(m.multimesh_set_custom_aabb(0x700, {-1, -1, 0, 4, 4, 0}, 5).changed, "a new custom AABB");
  check(!m.multimesh_set_mesh(0x700, 0, 5).changed, "set_mesh(RID()) changes nothing (GLES3)");
  r = m.multimesh_set_mesh(0x700, 0x500, 5);
  check(r.changed && r.version == 9, "set_mesh: version 9");
  check(!m.multimesh_set_mesh(0x700, 0x500, 5).changed, "the same mesh again changes nothing");
  const grc::rs::Captured c5 = m.snapshot(5, 5);
  e = mm_entry(c5.state, 1);
  check(e->has_mesh && e->mesh == 1 && e->visible == 1 && e->custom_aabb[3] == 4.0f &&
            e->version == 9,
        "mesh 1, visible 1, the custom AABB, version 9");

  // A re-allocate: a new shape zeros the buffer and clamps visible (MIN, -1 stays -1).
  r = m.multimesh_allocate_data(0x700, 0, 0, true, true, false, 6);
  check(r.accepted && r.changed, "allocate to 0 instances");
  const grc::rs::Captured c6 = m.snapshot(6, 6);
  e = mm_entry(c6.state, 1);
  check(e->instances == 0 && e->visible == 0 && e->buffer->empty() && e->custom_aabb[3] == 4.0f,
        "0 instances: visible clamped to 0, an empty buffer, the custom AABB kept");
  const uint64_t version = e->version;
  r = m.multimesh_allocate_data(0x700, 0, 0, true, true, false, 7);
  check(r.accepted && r.changed && r.version == version + 1,
        "an identical allocate is accepted and moves the version (rule 2: allocate always)");
  check(!m.multimesh_allocate_data(0x700, -1, 0, false, false, false, 7).accepted,
        "a negative instance count is refused");
  check(!m.multimesh_allocate_data(0x700, 1, 2, false, false, false, 7).accepted,
        "an unknown transform format is refused");
  check(!m.multimesh_set_buffer(0x999, b.data(), b.size(), 7).known,
        "a multimesh tap on an unknown RID is not known");
  check(m.stats().multimesh_unknown == 1 && m.stats().live_multimeshes == 1, "stats");
}

// Rule 2's reasons, and add_multimesh's derived item-level entries (rule 7).
void test_multimesh_reasons() {
  using grc::rs2::MultimeshReason;
  using grc::rs2::MultimeshStatus;
  Mirror m;
  mm_scene(&m);
  const auto status = [&m](uint64_t frame) {
    return *mm_entry(m.snapshot(frame, frame).state, 1);
  };
  m.multimesh_allocate_data(0x700, 2, 1, false, false, false, 2);
  auto e = status(2);
  check(e.status == MultimeshStatus::Unsupported && e.reason == MultimeshReason::Multimesh3d &&
            e.format == grc::rs2::MultimeshFormat::ThreeD && e.buffer == nullptr,
        "TRANSFORM_3D: multimesh-3d, no buffer");
  check(m.multimesh_instance_set_transform(0x700, 1, {}, 2).accepted,
        "a 3d multimesh takes 3d transforms");
  const std::vector<Entry> entries = item_entries(m.snapshot(3, 3).state);
  check(std::find(entries.begin(), entries.end(),
                  Entry{1, "canvas_item_add_multimesh", UnsupportedReason::UnsupportedMultimesh}) !=
            entries.end(),
        "an add_multimesh naming an unsupported multimesh: unsupported-multimesh");
  m.multimesh_allocate_data(0x700, 2, 0, false, false, true, 4);
  check(status(4).reason == MultimeshReason::MultimeshIndirect, "use_indirect: multimesh-indirect");
  m.multimesh_allocate_data(0x700, 2, 0, false, false, false, 5);
  check(status(5).status == MultimeshStatus::Ok, "re-allocated 2d: ok again");
  m.multimesh_set_physics_interpolated(0x700, true, 6);
  check(status(6).reason == MultimeshReason::MultimeshInterpolated,
        "set_physics_interpolated(true): multimesh-interpolated");
  m.multimesh_set_physics_interpolated(0x700, false, 7);
  check(status(7).status == MultimeshStatus::Ok, "and back off: ok");
  const std::vector<float> b(16, 1.0f);
  check(m.multimesh_set_buffer_interpolated(0x700, b.data(), 16, 16, 8).changed,
        "set_buffer_interpolated always moves the version");
  check(!m.multimesh_set_buffer_interpolated(0x700, b.data(), 16, 15, 8).accepted,
        "a previous buffer of the wrong size is refused");
  check(status(8).reason == MultimeshReason::MultimeshInterpolated,
        "set_buffer_interpolated: multimesh-interpolated ...");
  m.multimesh_allocate_data(0x700, 2, 0, false, false, false, 9);
  check(status(9).status == MultimeshStatus::Ok, "... until a re-allocate");
  m.multimesh_set_mesh(0x700, 0x999, 10);
  e = status(10);
  check(e.reason == MultimeshReason::UnknownMesh && !e.has_mesh,
        "set_mesh on a mesh never seen: unknown-mesh, mesh null");
  m.multimesh_set_mesh(0x700, 0x500, 11);
  e = status(11);
  check(e.status == MultimeshStatus::Ok && e.has_mesh && e.mesh == 1, "a valid set_mesh: ok");

  Mirror small;
  mm_scene(&small, mm_options(64));  // 64 bytes: 1 instance of stride 16 fits, 2 do not
  e = *mm_entry(small.snapshot(1, 1).state, 1);
  check(e.reason == MultimeshReason::PayloadTooLarge && e.buffer == nullptr,
        "2 x 16 floats (128 B) over max_payload_bytes 64: payload-too-large");
  check(small.multimesh_set_buffer(0x700, ramp(32, 0).data(), 32, 2).changed,
        "without a shadow every accepted set_buffer moves the version");
  small.multimesh_allocate_data(0x700, 1, 0, true, true, false, 3);
  const grc::rs::Captured s3 = small.snapshot(3, 3);
  check(mm_entry(s3.state, 1)->status == MultimeshStatus::Ok,
        "1 x 16 floats (64 B): ok");

  // add_multimesh on a RID the mirror never saw created.
  Mirror u;
  mm_scene(&u);
  u.add_multimesh(100, 0x888, 0, 2);
  const Snapshot su = u.snapshot(2, 2).state;
  const auto &cmd = item(su, 1)->commands.back();
  check(cmd.kind == CommandKind::Unsupported && cmd.name == "canvas_item_add_multimesh" &&
            cmd.unsupported_reason == grc::rs2::UnsupportedCmdReason::UnknownMultimesh,
        "an unknown multimesh RID: unsupported / unknown-multimesh");
  const std::vector<Entry> ue = item_entries(su);
  check(ue.size() == 1 &&
            ue[0] == Entry{1, "canvas_item_add_multimesh", UnsupportedReason::UnknownMultimesh},
        "one derived unknown-multimesh entry");
}

// Rule 9: published when named; a freed multimesh is a tombstone while named, then leaves; its
// mesh keeps the mesh's tombstone (rule 6). And the state notes (rule 12).
void test_multimesh_publication_and_free() {
  using grc::rs2::MultimeshStatus;
  Mirror m;
  mm_scene(&m);
  m.multimesh_create(0x701, 1);  // never drawn
  m.multimesh_set_mesh(0x700, 0x500, 1);
  grc::rs::Captured c1 = m.snapshot(1, 1);
  check(c1.state.multimeshes.size() == 1 && c1.state.multimeshes[0].id == 1,
        "only the multimesh an add_multimesh names is in the table");
  auto notes = m.take_multimesh_states();
  check(notes.size() == 2 && notes[0].frame == 1 && notes[0].entry.id == 1 &&
            notes[0].entry.version == 3 && notes[1].entry.id == 2 && notes[1].rid == 0x701,
        "a state note per multimesh whose version moved, at the snapshot's frame");
  m.snapshot(2, 2);
  check(m.take_multimesh_states().empty(), "no version moved: no note");

  m.free_rid(0x500, 3);  // the mesh: its tombstone stays, a multimesh names it
  grc::rs::Captured c3 = m.snapshot(3, 3);
  check(mesh(c3.state, 1) != nullptr &&
            mesh(c3.state, 1)->status == grc::rs2::MeshStatus::Freed &&
            mm_entry(c3.state, 1)->has_mesh,
        "a freed mesh a multimesh names stays a tombstone (multimesh-ref)");
  auto r = m.multimesh_free(0x700, 4);
  check(r.accepted && r.changed && r.version == 4, "free: version + 1");
  check(!m.knows_multimesh(0x700), "the RID is forgotten");
  grc::rs::Captured c4 = m.snapshot(4, 4);
  const auto *e = mm_entry(c4.state, 1);
  check(e != nullptr && e->status == MultimeshStatus::Freed && e->version == 4 && !e->has_mesh &&
            e->instances == 0 && e->visible == -1 && !e->colors && !e->custom &&
            e->buffer == nullptr,
        "a named freed multimesh is a tombstone (rule 2's shape)");
  check(item_entries(c4.state).empty(), "a tombstone is not unsupported");
  notes = m.take_multimesh_states();
  check(notes.size() == 1 && notes[0].entry.status == MultimeshStatus::Freed && notes[0].rid == 0,
        "the free's note");
  m.clear(100, 5);
  grc::rs::Captured c5 = m.snapshot(5, 5);
  check(c5.state.multimeshes.empty() && m.stats().live_multimeshes == 1,
        "unnamed, the tombstone leaves (the never-drawn multimesh stays in the mirror)");
  m.free_rid(0x701, 6);
  notes = m.take_multimesh_states();
  check(notes.size() == 1 && notes[0].entry.id == 2 && notes[0].frame == 6 &&
            m.stats().live_multimeshes == 0,
        "free_rid of an unnamed multimesh: gone at once, with its last note");
  m.snapshot(6, 6);
  check(m.take_multimesh_states().empty(), "and noted once");
}

// stale-buffer (rule 11): the first multimesh whose buffer changes at or after the frame keeps
// its serial, so make_patch leaves buffer_f null over new floats.
void test_multimesh_stale_buffer_and_patch() {
  Mirror m;
  mm_scene(&m, mm_options(1u << 20, 3));
  grc::rs::Captured b = m.snapshot(1, 1);
  b.state.version = grc::rs2::ProtocolVersion::V24;
  const std::vector<float> f2 = ramp(32, 2.0f);
  m.multimesh_set_buffer(0x700, f2.data(), f2.size(), 2);
  grc::rs::Captured t = m.snapshot(2, 2);
  t.state.version = grc::rs2::ProtocolVersion::V24;
  grc::rs2::Transaction p = grc::rs2::make_patch(b.state, t.state);
  check(p.multimeshes.size() == 1 && p.multimesh_buffers_held.empty(),
        "before the frame a buffer change writes its floats");
  const grc::rs2::Transaction same = grc::rs2::make_patch(t.state, t.state);
  check(same.multimeshes.empty() && same.removed_multimeshes.empty(),
        "a repeated target (stale-coalesce): no entry, no floats");
  const std::vector<float> f3 = ramp(32, 3.0f);
  m.multimesh_set_buffer(0x700, f3.data(), f3.size(), 3);
  grc::rs::Captured t3 = m.snapshot(3, 3);
  t3.state.version = grc::rs2::ProtocolVersion::V24;
  p = grc::rs2::make_patch(t.state, t3.state);
  check(p.multimeshes.size() == 1 && p.multimesh_buffers_held.size() == 1,
        "stale-buffer: the entry moves (version) but its buffer_f stays null");
}

// HC1, LAR3: the pending queue (Mirror::take_pending_material_refs, which replaced G8m's epoch).
// A known material whose shader is known queues nothing; an unknown material is queued once (the
// same unknown RID again is no assignment); a material's unknown shader is queued with the item
// that takes it, or found through one item pass when it was set after its items took it; a later
// call makes an entry stale; with the queue off (the default) nothing is queued.
void test_same_value_set_material_keeps_epoch() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.canvas_item_create(101, 1);
  m.material_create(0x700, 1);
  m.material_create(0x701, 1);
  m.set_material(100, 0x999, 1);
  check(!m.has_pending_material_refs(), "queue off: nothing queued");
  m.set_material(100, 0, 1);
  m.set_material_refs_queue(true);
  check(!m.set_material(100, 0x700, 1) && !m.set_material(100, 0x700, 2) &&
            !m.set_material(101, 0x700, 3) && !m.has_pending_material_refs(),
        "a known material with a known shader queues nothing");
  check(m.set_material(100, 0x999, 7), "an unknown material is reported to the hook");
  check(m.has_pending_material_refs(), "and queued");
  check(m.set_material(100, 0x999, 8), "the same unknown RID again: still unknown");
  auto pending = m.take_pending_material_refs();
  check(pending.items.size() == 1 && pending.items[0].first == 100 &&
            pending.items[0].second == 0x999 && pending.materials.empty() &&
            !m.has_pending_material_refs(),
        "queued once, drained");
  m.material_create_from_shader(0x702, 0x555, 9);
  m.set_material(101, 0x702, 9);
  pending = m.take_pending_material_refs();
  check(pending.materials.size() == 1 && pending.materials[0].material == 0x702 &&
            pending.materials[0].shader == 0x555 && pending.materials[0].items.size() == 1 &&
            pending.materials[0].items[0] == 101 && m.material_refs_scans() == 0,
        "an unknown shader is queued with the item that takes its material, no item pass");
  m.set_material(100, 0x701, 10);
  m.material_set_shader(0x701, 0x556, 10);
  pending = m.take_pending_material_refs();
  check(pending.materials.size() == 1 && pending.materials[0].items.size() == 1 &&
            pending.materials[0].items[0] == 100 && m.material_refs_scans() == 1,
        "a shader set after its items took the material: one item pass finds them");
  m.set_material(100, 0x998, 11);
  m.material_create(0x998, 11);
  m.set_material(100, 0x998, 12);
  pending = m.take_pending_material_refs();
  check(pending.items.empty() && pending.materials.empty(), "a stale entry is dropped");
  m.set_material(100, 0x999, 13);
  Snapshot s = m.snapshot(1, 1).state;
  check(has_material_entry(s, 1) && !item(s, 1)->has_material,
        "and the item still names an unknown material");
  m.set_material_refs_queue(false);
  check(!m.has_pending_material_refs(), "turning the queue off clears it");
}

// --- PM5: particles (render-stream.md "Particles") ---------

grc::rs::Mirror::ParticlesOptions pt_options(uint64_t drop_restart = 0) {
  grc::rs::Mirror::ParticlesOptions o;
  o.enabled = true;
  o.state_notes = true;
  o.drop_restart_frame = drop_restart;
  return o;
}

const grc::rs2::ParticlesEntry *pt_entry(const Snapshot &s, uint32_t id) {
  for (const auto &p : s.particles) {
    if (p.id == id) return &p;
  }
  return nullptr;
}

using PtOp = grc::rs::Mirror::ParticlesOp;

grc::rs::Mirror::ParticlesArgs pt_i(int64_t v, uint64_t rid = 0) {
  grc::rs::Mirror::ParticlesArgs a;
  a.i = v;
  a.rid = rid;
  return a;
}

grc::rs::Mirror::ParticlesArgs pt_f(std::vector<float> f) {
  grc::rs::Mirror::ParticlesArgs a;
  a.f = std::move(f);
  return a;
}

// A /12 mirror: item 100 (rid 100) drawing emitter 1 (rid 0x900), mode 2d, with mesh 1 (0x500).
void pt_scene(Mirror *m, const grc::rs::Mirror::ParticlesOptions &options = pt_options()) {
  bind_root(m);
  m->set_v11(v11_options(grc::rs2::MeshDynamicMode::Auto));
  m->set_multimesh(mm_options());
  m->set_particles(options);
  m->canvas_item_create(100, 1);
  m->mesh_create(0x500, 1);
  m->particles_create(0x900, 1);
  m->particles_call(0x900, PtOp::SetMode, pt_i(0), 1);
  m->add_particles(100, 0x900, 0, 1);
}

// "As built (PM5)" rule 4: bind poses set while trails are off are kept but not carried.
void test_particles_trail_poses_need_trails() {
  Mirror m;
  pt_scene(&m);
  std::vector<float> pose = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, -4, 0};
  m.particles_call(0x900, PtOp::SetTrailBindPoses, pt_f(pose), 1);
  Snapshot s1 = m.snapshot(1, 1).state;
  const auto *e = pt_entry(s1, 1);
  check(e != nullptr && !e->trails && e->trail_poses == 0 && e->floats->size() == 31,
        "poses while trails are off: trail_poses 0, 31 floats on the wire");
  grc::rs::Mirror::ParticlesArgs on = pt_i(1);
  on.f = {0.5f};
  m.particles_call(0x900, PtOp::SetTrails, on, 2);
  Snapshot s2 = m.snapshot(2, 2).state;
  e = pt_entry(s2, 1);
  check(e != nullptr && e->trails && e->trail_poses == 1 && e->floats->size() == 43 &&
            (*e->floats)[31 + 10] == -4.0f,
        "trails on: the kept pose returns (trail_poses 1, 43 floats)");
}

// PM7: an adopted emitter, its references and its
// subemitter linked once that one is adopted too.
void test_particles_adopt() {
  using grc::rs2::ParticlesStatus;
  Mirror m;
  bind_root(&m);
  m.set_v11(v11_options(grc::rs2::MeshDynamicMode::Auto));
  m.set_multimesh(mm_options());
  m.set_particles(pt_options());
  m.canvas_item_create(100, 1);
  m.canvas_item_create(101, 1);
  m.mesh_create(0x500, 1);
  grc::rs::Mirror::ParticlesAdopt a;
  a.emitting = true;
  a.amount = 12;
  a.fixed_fps = 0;
  a.seed = 7;
  a.mode_2d = true;
  a.passes = {0x500};
  a.material = 0x777;  // unknown to the mirror: the entry's usual reason
  a.subemitter = 0x902;  // not adopted yet: left null
  a.floats.assign(31, 0.0f);
  a.floats[1] = 2.0f;
  auto r = m.particles_adopt(0x900, a, 1);
  check(r.known && r.accepted && r.id == 1 && r.version == 1 && r.restarts == 1,
        "adopt: id 1, version 1, the constructor's restart");
  check(!m.particles_adopt(0x900, a, 1).known, "adopting a known emitter does nothing");
  grc::rs::Mirror::ParticlesAdopt bad = a;
  bad.floats.resize(30);
  check(!m.particles_adopt(0x903, bad, 1).known, "adopt: the floats must be 31 + 12 x poses");
  m.add_particles(100, 0x900, 0, 1);
  Snapshot s1 = m.snapshot(1, 1).state;
  const auto *e = pt_entry(s1, 1);
  check(e != nullptr && e->origin == grc::rs2::Origin::Adopted && e->mode_2d && e->emitting &&
            e->amount == 12 && e->seed == 7 && e->restarts == 1 && e->subemitter == 0 &&
            e->draw_passes == std::vector<uint32_t>({1}) &&
            e->status == ParticlesStatus::Unsupported &&
            e->reason == grc::rs2::ParticlesReason::UnknownMaterial && (*e->floats)[1] == 2.0f,
        "adopted entry: origin adopted, the getters, mesh 1, unknown-material");
  grc::rs::Mirror::ParticlesAdopt sub;
  sub.mode_2d = true;
  sub.passes = {0x500};
  sub.floats.assign(31, 0.0f);
  r = m.particles_adopt(0x902, sub, 2);
  check(r.known && r.id == 2, "the subemitter adopted later: id 2");
  r = m.particles_call(0x900, PtOp::SetSubemitter, pt_i(0, 0x902), 2);
  check(r.accepted && r.changed && r.ref_id == 2, "the link, as particles_set_subemitter");
  Snapshot s2 = m.snapshot(2, 2).state;
  e = pt_entry(s2, 1);
  check(e != nullptr && e->subemitter == 2 && pt_entry(s2, 2) != nullptr &&
            pt_entry(s2, 2)->origin == grc::rs2::Origin::Adopted,
        "the subemitter published through its parent");
  // LAR5: the registry's fresh emitter is the mirror's fresh entry (GLES3's defaults), so an
  // emitter adopted from an untouched record equals one created under the hooks.
  m.particles_create(0x910, 3);
  grc::rs::Mirror::ParticlesAdopt fresh;
  const grc::rs::RegistryParticles rec;
  fresh.mode_2d = rec.mode_2d;
  fresh.interpolate = rec.interpolate;
  fresh.fixed_fps = rec.fixed_fps;
  fresh.floats.assign(rec.floats.begin(), rec.floats.end());
  m.particles_adopt(0x911, fresh, 3);
  m.add_particles(101, 0x910, 0, 3);
  m.add_particles(101, 0x911, 0, 3);
  Snapshot s3 = m.snapshot(3, 3).state;
  const auto *born = pt_entry(s3, 3);
  const auto *adopted = pt_entry(s3, 4);
  check(born != nullptr && adopted != nullptr && born->mode_2d == adopted->mode_2d &&
            born->fixed_fps == adopted->fixed_fps && born->interpolate == adopted->interpolate &&
            born->amount == adopted->amount && *born->floats == *adopted->floats,
        "LAR5: the registry's fresh emitter equals the mirror's");
  // LAR5: particles_float_slots names the slots particles_call writes.
  const std::pair<PtOp, std::pair<std::size_t, std::size_t>> slots[] = {
      {PtOp::SetAmountRatio, {0, 1}},         {PtOp::SetLifetime, {1, 1}},
      {PtOp::SetPreProcessTime, {2, 1}},      {PtOp::SetExplosivenessRatio, {3, 1}},
      {PtOp::SetRandomnessRatio, {4, 1}},     {PtOp::SetSpeedScale, {5, 1}},
      {PtOp::SetCollisionBaseSize, {6, 1}},   {PtOp::SetTrails, {7, 1}},
      {PtOp::SetInterpToEnd, {8, 1}},         {PtOp::RequestProcessTime, {9, 1}},
      {PtOp::SetCustomAabb, {10, 6}},         {PtOp::SetEmissionTransform, {16, 12}},
      {PtOp::SetEmitterVelocity, {28, 3}}};
  bool slots_ok = true;
  for (const auto &op : slots) {
    std::size_t at = 99, count = 99;
    if (!grc::rs::Mirror::particles_float_slots(op.first, &at, &count) || at != op.second.first ||
        count != op.second.second) {
      slots_ok = false;
      continue;
    }
    const std::uint32_t id = m.particles_create(0x920, 4).id;
    grc::rs::Mirror::ParticlesArgs args;
    args.i = 1;
    args.f.assign(count, 42.0f);
    m.particles_call(0x920, op.first, args, 4);
    m.add_particles(101, 0x920, 0, 4);
    Snapshot s4 = m.snapshot(4, 4).state;
    const auto *e4 = pt_entry(s4, id);
    for (std::size_t k = 0; e4 != nullptr && k < count; ++k) {
      slots_ok = slots_ok && (*e4->floats)[at + k] == 42.0f;
    }
    slots_ok = slots_ok && e4 != nullptr;
    m.particles_free(0x920, 4);
  }
  std::size_t at = 0, count = 0;
  check(slots_ok && !grc::rs::Mirror::particles_float_slots(PtOp::SetAmount, &at, &count) &&
            !grc::rs::Mirror::particles_float_slots(PtOp::Restart, &at, &count),
        "LAR5: particles_float_slots matches particles_call's slots");
}

// GLES3's defaults, version moves by value / bit pattern, the counters always move.
void test_particles_defaults_and_versions() {
  using grc::rs2::ParticlesStatus;
  Mirror m;
  pt_scene(&m);
  Snapshot s1 = m.snapshot(1, 1).state;
  const auto *e = pt_entry(s1, 1);
  check(e != nullptr && e->status == ParticlesStatus::Ok && e->version == 2 && e->mode_2d &&
            !e->emitting && e->amount == 0 && e->interpolate && e->draw_order == 0 &&
            e->seed == 0 && e->fixed_fps == 30 && e->floats != nullptr && e->floats->size() == 31,
        "create (1) + set_mode 2d (2): ok, GLES3 defaults (fixed_fps 30), 31 floats");
  check(e != nullptr && (*e->floats)[0] == 1.0f && (*e->floats)[1] == 1.0f &&
            (*e->floats)[5] == 1.0f && (*e->floats)[6] == 0.01f && (*e->floats)[10] == -4.0f &&
            (*e->floats)[15] == 8.0f && (*e->floats)[16] == 1.0f && (*e->floats)[20] == 1.0f &&
            (*e->floats)[24] == 1.0f,
        "default floats: ratios 1, collision_base_size 0.01, AABB (-4,-4,-4,8,8,8), identity transform");
  auto r = m.particles_call(0x900, PtOp::SetAmount, pt_i(8), 2);
  check(r.known && r.accepted && r.changed && r.version == 3, "set_amount 8: version 3");
  r = m.particles_call(0x900, PtOp::SetAmount, pt_i(8), 2);
  check(r.accepted && !r.changed && r.version == 3, "an identical re-set costs nothing");
  r = m.particles_call(0x900, PtOp::SetLifetime, pt_f({2.0f}), 2);
  check(r.changed && r.version == 4, "set_lifetime: a float by bit pattern");
  std::vector<float> xf = {1, 0, 0, 0, 1, 0, 0, 0, 1, 100, 50, 0};
  m.particles_call(0x900, PtOp::SetEmissionTransform, pt_f(xf), 2);
  r = m.particles_call(0x900, PtOp::SetEmissionTransform, pt_f(xf), 2);
  check(!r.changed && r.version == 5, "the same emission transform each frame costs nothing");
  r = m.particles_call(0x900, PtOp::Restart, pt_i(0), 2);
  check(r.changed && r.version == 6, "restart always moves the version");
  r = m.particles_call(0x900, PtOp::RequestProcessTime, pt_f({0.0f}), 2);
  check(r.changed && r.version == 7, "request_process_time always moves it");
  r = m.particles_call(0x900, PtOp::RequestProcess, pt_i(0), 2);
  check(r.accepted && !r.changed, "request_process: accepted, nothing the entry carries");
  r = m.particles_call(0x900, PtOp::SetDrawPassMesh, pt_i(0, 0x500), 2);
  check(!r.accepted && !r.changed, "a draw pass mesh outside the pass list is refused");
  m.particles_call(0x900, PtOp::SetDrawPasses, pt_i(1), 2);
  r = m.particles_call(0x900, PtOp::SetDrawPassMesh, pt_i(0, 0x500), 2);
  check(r.accepted && r.changed && r.ref_id == 1, "set_draw_pass_mesh names mesh 1");
  r = m.particles_call(0x999, PtOp::SetAmount, pt_i(3), 2);
  check(!r.known && !r.accepted, "an unknown emitter changes nothing");
  Snapshot s2 = m.snapshot(2, 2).state;
  e = pt_entry(s2, 1);
  check(e != nullptr && e->amount == 8 && e->restarts == 1 && e->process_requests == 1 &&
            e->draw_passes == std::vector<uint32_t>({1}) && (*e->floats)[1] == 2.0f &&
            (*e->floats)[25] == 100.0f,
        "the entry carries the counters, the pass and the floats");
  const auto notes = m.take_particles_states();
  check(notes.size() == 2 && notes[0].frame == 1 && notes[1].frame == 2 &&
            notes[1].entry.version == e->version,
        "one state note per published frame whose version moved");
  m.snapshot(3, 3);
  check(m.take_particles_states().empty(), "no note without a change");
}

// Reasons, the item-level entries, unknown-particles, publication over subemitters, tombstones.
void test_particles_reasons_and_publication() {
  using grc::rs2::ParticlesStatus;
  using grc::rs2::ParticlesReason;
  using grc::rs2::UnsupportedReason;
  Mirror m;
  pt_scene(&m);
  m.particles_create(0x901, 1);  // emitter 2: 3d (the default), not drawn yet
  m.particles_create(0x902, 1);  // emitter 3: 2d, a subemitter of emitter 1 only
  m.particles_call(0x902, PtOp::SetMode, pt_i(0), 1);
  m.particles_call(0x900, PtOp::SetSubemitter, pt_i(0, 0x902), 1);
  m.canvas_item_create(101, 1);
  m.add_particles(101, 0x901, 0, 1);
  m.add_particles(101, 0x777, 0, 1);  // unknown
  Snapshot s = m.snapshot(1, 1).state;
  check(s.particles.size() == 3 && pt_entry(s, 3) != nullptr && pt_entry(s, 1)->subemitter == 3,
        "a published entry's subemitter is in the table");
  const auto *e2 = pt_entry(s, 2);
  check(e2 != nullptr && e2->status == ParticlesStatus::Unsupported &&
            e2->reason == ParticlesReason::Particles3d,
        "a 3d emitter in a canvas: particles-3d");
  bool unknown = false;
  bool unsupported = false;
  for (const auto &u : s.unsupported) {
    unknown = unknown || (u.op == "canvas_item_add_particles" && u.item == 2 &&
                          u.reason == UnsupportedReason::UnknownParticles);
    unsupported = unsupported || (u.op == "canvas_item_add_particles" && u.item == 2 &&
                                  u.reason == UnsupportedReason::UnsupportedParticles);
  }
  check(unknown && unsupported, "unknown-particles and the derived unsupported-particles entries");
  m.particles_call(0x900, PtOp::SetProcessMaterial, pt_i(0, 0xabc), 2);
  Snapshot s2 = m.snapshot(2, 2).state;
  check(pt_entry(s2, 1)->status == ParticlesStatus::Unsupported &&
            pt_entry(s2, 1)->reason == ParticlesReason::UnknownMaterial &&
            pt_entry(s2, 1)->process_material == 0,
        "an unknown process material: unknown-material, written as null");
  // Free emitter 2 while drawn: a tombstone; then stop drawing it: it leaves.
  const auto fr = m.particles_free(0x901, 3);
  check(fr.known && fr.changed, "free moves the version");
  Snapshot s3 = m.snapshot(3, 3).state;
  const auto *t = pt_entry(s3, 2);
  check(t != nullptr && t->status == ParticlesStatus::Freed && t->floats == nullptr &&
            !t->mode_2d,
        "a freed emitter still drawn is a tombstone keeping its JSON fields");
  m.clear(101, 4);
  Snapshot s4 = m.snapshot(4, 4).state;
  check(pt_entry(s4, 2) == nullptr, "a tombstone nothing names leaves");
  s3.version = s4.version = grc::rs2::ProtocolVersion::V24;
  const grc::rs2::Transaction p = grc::rs2::make_patch(s3, s4);
  check(p.removed_particles == std::vector<uint32_t>({2}), "removed_particles [2]");
}

// The emit log: emits of a frame form one chunk; (B, T] over a gap; drop-restart skews the wire.
void test_particles_emits_and_drop_restart() {
  Mirror m;
  pt_scene(&m, pt_options(3));
  Snapshot s1 = m.snapshot(1, 1).state;
  grc::rs::Mirror::ParticlesArgs emit;
  emit.f.assign(23, 0.5f);
  emit.flags = 5;
  m.particles_call(0x900, PtOp::Emit, emit, 2);
  m.particles_call(0x900, PtOp::Emit, emit, 2);
  Snapshot s2 = m.snapshot(2, 2).state;
  m.particles_call(0x900, PtOp::Restart, pt_i(0), 3);  // dropped from the wire (frame 3)
  const auto r = m.particles_call(0x900, PtOp::Emit, emit, 3);
  check(r.restarts == 1, "the hook log's emit carries the host's true restarts");
  Snapshot s3 = m.snapshot(3, 3).state;
  s1.version = s2.version = s3.version = grc::rs2::ProtocolVersion::V24;
  check(grc::rs2::make_full(s2).particle_emits.size() == 2 &&
            grc::rs2::make_full(s3).particle_emits.size() == 1,
        "a full lists its own frame's emits");
  const grc::rs2::Transaction p = grc::rs2::make_patch(s1, s3);
  check(p.particle_emits.size() == 3 && p.particle_emits[0].flags == 5 &&
            p.particle_emits[2].restarts == 0,
        "a patch over a gap lists (B, T]; drop-restart: the wire's restarts did not move");
  const auto *e = pt_entry(s3, 1);
  check(e != nullptr && e->restarts == 0 && e->emits == 3, "the wire entry misses the restart");
  const auto notes = m.take_particles_states();
  check(!notes.empty() && notes.back().entry.restarts == 1 &&
            notes.back().entry.version == e->version + 1,
        "the hook log's state line has the host's true restarts and version");
  // The tail is bounded.
  for (int f = 4; f < 4 + 5; ++f) {
    for (int i = 0; i < 1000; ++i) {
      m.particles_call(0x900, PtOp::Emit, emit, static_cast<uint64_t>(f));
    }
    m.snapshot(static_cast<uint64_t>(f), static_cast<uint64_t>(f));
  }
  Snapshot last = m.snapshot(9, 9).state;
  size_t held = 0;
  for (const auto &chunk : *last.emit_tail) held += chunk->emits.size();
  check(held == grc::rs2::kParticleEmitTail, "the emit tail holds exactly the last 4,096 emits");
}

// The particle_process_material builtin and the wire form of an Array parameter.
void test_particles_builtin_and_array() {
  using grc::rs2::ShaderStatus;
  Mirror m;
  pt_scene(&m);
  grc::rs::ShaderCodeInput input = shader_input("shader_type particles;\n", "unsupported",
                                                "shader-mode");
  input.copy.mode = "particles";
  m.shader_create_from_code(0x600, input, 1);
  m.material_create(0x610, 1);
  m.material_set_shader(0x610, 0x600, 1);
  grc::rs::DecodedParam array;
  array.type = "array";
  array.status = "unsupported";
  array.reason = "param-type";
  array.array_form = true;
  array.array_type = "int32";
  array.array_n = 2;
  array.array_f = {1.0, 0.0};
  m.material_set_param(0x610, "particle_flags", array, 1);
  m.particles_call(0x900, PtOp::SetProcessMaterial, pt_i(0, 0x610), 1);
  const auto candidates = m.ppm_candidates();
  check(candidates.size() == 1 && candidates[0].shader_rid == 0x600 &&
            candidates[0].pairs.size() == 1 && candidates[0].pairs[0].first == 0x610 &&
            candidates[0].pairs[0].second == 100,
        "the candidate: shader, (process material, drawing item)");
  Snapshot before = m.snapshot(1, 1).state;
  check(before.shaders[0].status == ShaderStatus::Unsupported && !before.shaders[0].has_ppm,
        "unkeyed: shader-mode");
  check(before.materials[0].status == grc::rs2::MaterialStatus::Ok &&
            before.materials[0].params.size() == 1,
        "the plain Array is a supported material parameter");
  grc::rs2::BuiltinParticleProcessMaterial key;
  key.emission_shape = 3;
  key.textures = 1u << 8;
  m.set_shader_ppm(0x600, key);
  check(m.ppm_candidates().empty(), "a keyed shader is no candidate");
  Snapshot s = m.snapshot(2, 2).state;
  const auto &sh = s.shaders[0];
  check(sh.status == ShaderStatus::Ok && sh.has_ppm && sh.ppm == key,
        "the resolved process material has a builtin shader key");
  check(m.stats().ppm_resolved == 1, "counted");
  s.version = grc::rs2::ProtocolVersion::V24;
  const grc::rs2::Transaction t = grc::rs2::make_full(s);
  check(!t.particles.empty() && t.shaders[0].has_ppm &&
            t.shaders[0].status == ShaderStatus::Ok &&
            t.materials[0].status == grc::rs2::MaterialStatus::Ok,
        "the full transaction carries the particles, builtin shader and material");
  m.set_shader_policy(grc::rs2::ShaderPolicy::ParametersOnly);
  const auto strict = m.snapshot(3, 3);
  check(strict.state.shaders[0].has_ppm &&
            strict.state.shaders[0].source == grc::rs2::ShaderSource::Withheld &&
            strict.payloads.count(input.copy.hash) == 0,
        "parametersOnly keeps the particle key without its process code");
  // Disabled particle capture still marks the drawing command unsupported.
  Mirror off;
  bind_root(&off);
  off.canvas_item_create(100, 1);
  off.particles_create(0x900, 1);
  off.add_particles(100, 0x900, 0, 1);
  Snapshot o = off.snapshot(1, 1).state;
  check(o.particles.empty() && item(o, 1)->commands.size() == 1 &&
            item(o, 1)->commands[0].kind == CommandKind::Unsupported,
        "disabled: no table, the command is unsupported-op");
}

// Particle source is usable once the emitter proves its material is a ShaderMaterial.
void write_test_wire(const std::string &prefix, const std::vector<Snapshot> &states, bool particles);

void test_particles_program(const char *prefix) {
  using namespace grc::rs2;
  auto input = [](const std::string &code, bool time_carried) {
    auto scan = grc::rs::scan_shader_code(code, time_carried);
    auto in = shader_input(code, scan.reason.empty() ? "ok" : "unsupported", scan.reason.c_str());
    in.copy.mode = scan.mode;
    in.copy.uses = scan.uses;
    in.copy.globals = scan.globals;
    in.copy.globals_parsed = scan.globals_parsed;
    return in;
  };
  const std::string code = "shader_type particles;\nuniform float gain; uniform sampler2D tex;"
                           "\nvoid process() { VELOCITY.x = gain; }";
  for (ShaderPolicy policy : {ShaderPolicy::Source, ShaderPolicy::Params,
                              ShaderPolicy::Exclude, ShaderPolicy::ParametersOnly}) {
    Mirror m;
    pt_scene(&m);
    m.set_shader_policy(policy);
    const auto program = input(code, true);
    m.shader_create_from_code(0x600, program, 1);
    m.material_create(0x610, 1);
    m.material_set_shader(0x610, 0x600, 1);
    m.material_set_param(0x610, "gain", scalar("float", {2.5}), 1);
    grc::rs::PayloadPtr bytes;
    const auto copy = rgba8_copy(4, 4, fill(4, 4, 10), &bytes);
    m.texture_2d_create(0x620, copy, bytes, 1);
    grc::rs::DecodedParam tex;
    tex.type = "rid";
    tex.n = 1;
    tex.tex_rid = 0x620;
    m.material_set_param(0x610, "tex", tex, 1);
    m.particles_call(0x900, PtOp::SetProcessMaterial, pt_i(0, 0x610), 1);
    const auto before = m.snapshot(1, 1);
    check(before.state.shaders[0].status == ShaderStatus::Unsupported &&
              before.state.shaders[0].reason == ShaderReason::ShaderMode,
          "program: unresolved class leaves shader-mode");
    m.set_shader_particle_program(0x600);
    const auto after = m.snapshot(2, 2);
    const auto &sh = after.state.shaders[0];
    const bool excluded = policy == ShaderPolicy::Exclude;
    check(sh.status == (excluded ? ShaderStatus::Unsupported : ShaderStatus::Ok) &&
              sh.has_reason == excluded && (!excluded || sh.reason == ShaderReason::ShaderExcluded) &&
              !sh.has_ppm && !sh.has_builtin && sh.version > before.state.shaders[0].version,
          "program: resolved ShaderMaterial verdict and version");
    check(sh.source == (policy == ShaderPolicy::Source ? ShaderSource::Payload : ShaderSource::Withheld) &&
              after.payloads.count(program.copy.hash) == (policy == ShaderPolicy::Source ? 1 : 0),
          "program: shader policy governs payload");
    const auto &mat = after.state.materials[0];
    check(mat.status == MaterialStatus::Ok && mat.params.size() == 2 &&
              mat.params[0].floats[0] == 2.5 && mat.params[1].has_tex &&
              mat.params[1].tex == 1 && after.state.particles[0].process_material == mat.id,
          "program: material retains values and texture and emitter links to it");
    if (prefix && policy == ShaderPolicy::Source) {
      write_test_wire(prefix, {before.state, after.state}, true);
    }
    const auto verdicts = m.take_global_shader_verdicts();
    check(verdicts.size() == 1 && verdicts[0].known && verdicts[0].reason.empty() &&
              verdicts[0].material_rids == std::vector<uint64_t>{0x610} &&
              mat.version > before.state.materials[0].version,
          "program: shader and material versions reach the resource log");
    check(m.ppm_candidates().empty(), "program: classified shader needs no further resolution");
    m.set_shader_particle_program(0x600);
    check(m.snapshot(3, 3).state.shaders[0].version == sh.version,
          "program: repeated classification does not change version");
  }
  for (bool time_carried : {false, true}) {
    Mirror m;
    pt_scene(&m);
    m.set_carry_shader_time(time_carried);
    m.set_canvas2d(true);
    grc::rs::GlobalValue speed;
    speed.kind = grc::rs::GlobalValue::Kind::Float;
    speed.d = 1.0;
    m.global_shader_call({grc::rs::GlobalShaderCall::Add, "speed",
                          static_cast<std::int32_t>(grc::rs::GlobalType::Float), speed});
    m.service_globals();
    const auto globals = input("shader_type particles; global uniform float speed;"
                               "void process() { VELOCITY.x = speed; }", time_carried);
    m.shader_create_from_code(0x600, globals, 1);
    m.set_shader_particle_program(0x600);
    auto before = m.snapshot(1, 1);
    check(before.state.shaders[0].status == ShaderStatus::Unsupported &&
              before.state.shaders[0].reason == ShaderReason::ShaderGlobalUniform,
          "program: global uniforms remain unsupported");
    auto changed = input("shader_type particles; void process() { VELOCITY.x = TIME; }",
                         time_carried);
    m.shader_set_code(0x600, changed, 2);
    m.judge_shader_copy(0x600, &changed.copy);
    const auto epoch = m.epoch();
    m.set_shader_time(1.25);
    check((m.epoch() > epoch) == time_carried &&
              changed.copy.status == (time_carried ? "ok" : "unsupported"),
          "program: hook verdict and time-only updates follow changed code");
    auto after = m.snapshot(2, 2);
    const auto &sh = after.state.shaders[0];
    check(sh.version > before.state.shaders[0].version &&
              sh.status == (time_carried ? ShaderStatus::Ok : ShaderStatus::Unsupported) &&
              (time_carried || sh.reason == ShaderReason::ShaderTime) &&
              after.state.shader_time.has_value() == time_carried,
          "program: changed code retains class and requires carried TIME");
  }
  Mirror placeholder;
  pt_scene(&placeholder);
  placeholder.shader_create_from_code(
      0x600, input("shader_type particles;\n// Synthetic\nvoid process() {}", true), 1);
  const auto p = placeholder.snapshot(1, 1);
  check(p.state.shaders[0].status == ShaderStatus::Unsupported &&
            p.state.shaders[0].reason == ShaderReason::ShaderMode && !p.state.shaders[0].has_ppm,
        "program: unclassified placeholder stays unsupported");
}

// LATE-CMBT: a post-arm process material whose material_create_from_shader named a pre-arm shader
// RID (unknown to the mirror) is `unknown-shader`; ppm_unknown_candidates lists its (material, item)
// pairs so the frame-boundary resolve can re-key it through the particle_process_material builtin.
void test_ppm_unknown_candidates() {
  Mirror m;
  pt_scene(&m);
  m.material_create_from_shader(0x610, 0x600, 1);  // 0x600 is never created: unknown shader
  m.particles_call(0x900, PtOp::SetProcessMaterial, pt_i(0, 0x610), 1);
  const auto unknown = m.ppm_unknown_candidates();
  check(unknown.size() == 1 && unknown[0].first == 0x610 && unknown[0].second == 100,
        "an unknown-shader process material is a candidate (material RID, drawing item RID)");
  const Snapshot s = m.snapshot(1, 1).state;
  check(s.materials[0].status == grc::rs2::MaterialStatus::Unsupported &&
            s.materials[0].reason == grc::rs2::MaterialReason::UnknownShader,
        "the material is unknown-shader until re-keyed");
  // Re-key it (as the resolve does): once the shader is known the material is no longer a candidate.
  grc::rs::ShaderCodeInput input = shader_input("shader_type particles;\n", "unsupported",
                                                "shader-mode");
  m.shader_create_from_code(0x600, input, 2);
  m.material_set_shader(0x610, 0x600, 2);
  check(m.ppm_unknown_candidates().empty(), "a material whose shader is known is no candidate");
}

// LAR4: the process-material queue replaces the ppm epoch. Off by default (nothing recorded). On,
// a draw of an emitter that needs keying queues it with its drawing item (no item walk), a process
// material set or a material's shader binding queues the emitter alone (one counted walk finds its
// drawers), a drained queue is empty, and a draw of an emitter that needs nothing queues nothing.
void test_ppm_queue() {
  Mirror m;
  pt_scene(&m);  // item 100 draws emitter 0x900
  grc::rs::ShaderCodeInput input = shader_input("shader_type particles;\n", "unsupported",
                                                "shader-mode");
  input.copy.mode = "particles";
  m.shader_create_from_code(0x600, input, 1);
  m.material_create(0x610, 1);
  m.material_set_shader(0x610, 0x600, 1);
  m.particles_call(0x900, PtOp::SetProcessMaterial, pt_i(0, 0x610), 1);
  m.add_particles(100, 0x900, 0, 1);
  check(!m.has_pending_ppm() && m.take_ppm_candidates().builtin.empty(),
        "ppm queue: off by default, nothing recorded");
  m.set_ppm_queue(true);
  m.clear(100, 2);
  m.add_particles(100, 0x900, 0, 2);
  check(m.has_pending_ppm(), "ppm queue: a draw of an unkeyed emitter queues it");
  auto c = m.take_ppm_candidates();
  check(c.builtin.size() == 1 && c.builtin[0].shader_rid == 0x600 &&
            c.builtin[0].pairs.size() == 1 && c.builtin[0].pairs[0].first == 0x610 &&
            c.builtin[0].pairs[0].second == 100 && m.ppm_scans() == 0,
        "ppm queue: the candidate from the draw's item, no item walk");
  check(!m.has_pending_ppm() && m.take_ppm_candidates().builtin.empty(),
        "ppm queue: drained, nothing left");
  m.material_set_shader(0x610, 0x600, 3);  // a binding: the emitters on the material, no item
  c = m.take_ppm_candidates();
  check(c.builtin.size() == 1 && c.builtin[0].pairs.size() == 1 &&
            c.builtin[0].pairs[0].second == 100 && m.ppm_scans() == 1,
        "ppm queue: a material's binding queues its emitter; one walk finds the drawer");
  m.material_create(0x611, 3);
  m.material_set_shader(0x611, 0x600, 3);
  m.particles_call(0x900, PtOp::SetProcessMaterial, pt_i(0, 0x611), 3);
  c = m.take_ppm_candidates();
  check(c.builtin.size() == 1 && c.builtin[0].pairs.size() == 1 &&
            c.builtin[0].pairs[0].first == 0x611 && m.ppm_scans() == 2,
        "ppm queue: a process material set queues the emitter");
  check(c.builtin.size() == 1 && m.ppm_resolve_candidates().builtin.size() == 1,
        "ppm queue: the drain agrees with the every-emitter oracle");
  grc::rs2::BuiltinParticleProcessMaterial key;
  key.emission_shape = 1;
  m.set_shader_ppm(0x600, key);
  m.clear(100, 4);
  m.add_particles(100, 0x900, 0, 4);
  check(!m.has_pending_ppm(), "ppm queue: a draw of a keyed emitter queues nothing");
  m.material_set_shader(0x611, 0x601, 5);  // an unknown shader: LATE-CMBT's case
  c = m.take_ppm_candidates();
  check(c.builtin.empty() && c.unknown_shader.size() == 1 && c.unknown_shader[0].first == 0x611 &&
            c.unknown_shader[0].second == 100,
        "ppm queue: an unknown-shader binding queues the emitter for the re-key");
  m.set_ppm_queue(false);
  m.material_set_shader(0x611, 0x600, 6);
  check(!m.has_pending_ppm(), "ppm queue: off again, nothing recorded");
}

// B3: ppm_resolve_candidates gives rs_adopt.cpp's frame-boundary resolve all three lists in one
// pass. Each list equals its single-list function (ppm_candidates, ppm_unknown_candidates,
// ppm_unknown_material_candidates) and the lists the old per-list walks built: a builtin candidate
// per unkeyed particles shader with a (material, item) pair per drawing item, an (unknown-shader
// material, item) pair, and an (emitter, unknown material, item) triple. An emitter nothing draws,
// a freed one, and one with no process material are in no list.
void test_ppm_resolve_candidates() {
  using Candidates = grc::rs::Mirror::PpmResolveCandidates;
  auto same = [](const Candidates &c, const Mirror &m) {
    const auto builtin = m.ppm_candidates();
    const auto unknown_material = m.ppm_unknown_material_candidates();
    bool ok = c.builtin.size() == builtin.size() && c.unknown_shader == m.ppm_unknown_candidates() &&
              c.unknown_material.size() == unknown_material.size();
    for (size_t i = 0; ok && i < builtin.size(); ++i) {
      ok = c.builtin[i].shader_rid == builtin[i].shader_rid &&
           c.builtin[i].pairs == builtin[i].pairs;
    }
    for (size_t i = 0; ok && i < unknown_material.size(); ++i) {
      ok = c.unknown_material[i].particles == unknown_material[i].particles &&
           c.unknown_material[i].material == unknown_material[i].material &&
           c.unknown_material[i].item == unknown_material[i].item;
    }
    return ok;
  };
  {
    // pt_scene alone: one emitter, drawn, with no process material: nothing to resolve.
    Mirror m;
    pt_scene(&m);
    const Candidates c = m.ppm_resolve_candidates();
    check(c.builtin.empty() && c.unknown_shader.empty() && c.unknown_material.empty(),
          "resolve candidates: no emitter needs resolving, all three lists empty");
    check(same(c, m), "resolve candidates: empty agrees with the single lists");
    Mirror off;
    bind_root(&off);  // particles disabled: never a candidate
    check(off.ppm_resolve_candidates().builtin.empty(), "resolve candidates: disabled, empty");
  }
  {
    // The existing fixtures, through the combined call.
    Mirror m;
    pt_scene(&m);
    grc::rs::ShaderCodeInput input = shader_input("shader_type particles;\n", "unsupported",
                                                  "shader-mode");
    input.copy.mode = "particles";
    m.shader_create_from_code(0x600, input, 1);
    m.material_create(0x610, 1);
    m.material_set_shader(0x610, 0x600, 1);
    m.particles_call(0x900, PtOp::SetProcessMaterial, pt_i(0, 0x610), 1);
    Candidates c = m.ppm_resolve_candidates();
    check(c.builtin.size() == 1 && c.builtin[0].shader_rid == 0x600 &&
              c.builtin[0].pairs.size() == 1 && c.builtin[0].pairs[0].first == 0x610 &&
              c.builtin[0].pairs[0].second == 100 && c.unknown_shader.empty() &&
              c.unknown_material.empty(),
          "resolve candidates: the builtin fixture (shader, (material, item))");
    check(same(c, m), "resolve candidates: the builtin fixture agrees with ppm_candidates");
    m.set_shader_ppm(0x600, grc::rs2::BuiltinParticleProcessMaterial());
    c = m.ppm_resolve_candidates();
    check(c.builtin.empty() && c.unknown_shader.empty() && c.unknown_material.empty(),
          "resolve candidates: a keyed shader leaves every list empty");
  }
  {
    Mirror m;
    pt_scene(&m);
    m.material_create_from_shader(0x610, 0x600, 1);  // unknown shader
    m.particles_call(0x900, PtOp::SetProcessMaterial, pt_i(0, 0x610), 1);
    const Candidates c = m.ppm_resolve_candidates();
    check(c.builtin.empty() && c.unknown_shader.size() == 1 && c.unknown_shader[0].first == 0x610 &&
              c.unknown_shader[0].second == 100 && c.unknown_material.empty(),
          "resolve candidates: the unknown-shader fixture (material, item)");
    check(same(c, m), "resolve candidates: the unknown-shader fixture agrees");
  }
  {
    // The mix: emitter 0x900 (item 100) and 0x903 (items 101 and 102) on one unkeyed particles
    // shader; 0x901 (item 101) on an unknown-shader material; 0x902 (item 102) on an unknown
    // material; 0x904 on an unknown material but drawn by nothing; 0x905 on an unknown material,
    // drawn, then freed.
    Mirror m;
    pt_scene(&m);
    for (uint64_t item_rid : {101u, 102u}) m.canvas_item_create(item_rid, 1);
    for (uint64_t rid : {0x901u, 0x902u, 0x903u, 0x904u, 0x905u}) {
      m.particles_create(rid, 1);
      m.particles_call(rid, PtOp::SetMode, pt_i(0), 1);
    }
    grc::rs::ShaderCodeInput input = shader_input("shader_type particles;\n", "unsupported",
                                                  "shader-mode");
    input.copy.mode = "particles";
    m.shader_create_from_code(0x600, input, 1);
    m.material_create(0x610, 1);
    m.material_set_shader(0x610, 0x600, 1);
    m.material_create(0x613, 1);
    m.material_set_shader(0x613, 0x600, 1);
    m.material_create_from_shader(0x611, 0x6ff, 1);  // 0x6ff never created: unknown-shader
    m.particles_call(0x900, PtOp::SetProcessMaterial, pt_i(0, 0x610), 1);
    m.particles_call(0x903, PtOp::SetProcessMaterial, pt_i(0, 0x613), 1);
    m.particles_call(0x901, PtOp::SetProcessMaterial, pt_i(0, 0x611), 1);
    m.particles_call(0x902, PtOp::SetProcessMaterial, pt_i(0, 0x777), 1);  // unknown material
    m.particles_call(0x904, PtOp::SetProcessMaterial, pt_i(0, 0x778), 1);  // unknown, not drawn
    m.particles_call(0x905, PtOp::SetProcessMaterial, pt_i(0, 0x779), 1);  // unknown, freed
    m.add_particles(101, 0x901, 0, 1);
    m.add_particles(101, 0x903, 0, 1);
    m.add_particles(102, 0x902, 0, 1);
    m.add_particles(102, 0x903, 0, 1);
    m.add_particles(102, 0x905, 0, 1);
    m.particles_free(0x905, 1);
    const Candidates c = m.ppm_resolve_candidates();
    check(same(c, m), "resolve candidates: the mix agrees with the three single lists");
    std::vector<std::pair<uint64_t, uint64_t>> pairs;
    if (c.builtin.size() == 1) pairs = c.builtin[0].pairs;
    std::sort(pairs.begin(), pairs.end());
    check(c.builtin.size() == 1 && c.builtin[0].shader_rid == 0x600 &&
              pairs == std::vector<std::pair<uint64_t, uint64_t>>(
                           {{0x610, 100}, {0x613, 101}, {0x613, 102}}),
          "resolve candidates: one builtin shader, a pair per (material, drawing item)");
    check(c.unknown_shader == std::vector<std::pair<uint64_t, uint64_t>>({{0x611, 101}}),
          "resolve candidates: the unknown-shader material and its item");
    check(c.unknown_material.size() == 1 && c.unknown_material[0].particles == 0x902 &&
              c.unknown_material[0].material == 0x777 && c.unknown_material[0].item == 102,
          "resolve candidates: the drawn live unknown-material emitter only");
  }
}

void test_recover_index_notes() {
  using namespace grc::rs;
  Mirror m;
  bind_root(&m);
  m.material_create(0x700, 1);
  DecodedParam tex;
  tex.type = "rid";
  tex.n = 1;
  tex.tex_rid = 0x900;
  m.material_set_param(0x700, "src", tex, 1);
  check(m.stats().recover_index == 0 && m.recover_report(32).unresolved.empty(),
        "recovery notes default off");
  m.set_recover(true, true);
  m.material_set_param(0x700, "src", tex, 2);
  m.material_set_param(0x700, "src", tex, 2);
  m.material_set_param(0x700, "other", tex, 2);
  auto deps = m.recover_dependents(0x900, 16);
  check(deps.materials.size() == 1 && deps.materials[0].id == 1 &&
            deps.materials[0].params == std::vector<std::string>({"other", "src"}) &&
            m.stats().recover_index == 1,
        "unknown RID retained per parameter, deduplicated by material");
  auto snap = m.snapshot(2, 2).state;
  check(material(snap, 1)->status == grc::rs2::MaterialStatus::Unsupported &&
            material(snap, 1)->reason == grc::rs2::MaterialReason::UnknownTexture,
        "notes preserve material's unsupported wire verdict");
  m.canvas_item_create(0x300, 2);
  m.add_texture_rect(0x300, kRect, 0x900, false, kRed, false, 2);
  m.add_texture_rect(0x300, kRect, 0x900, false, kRed, false, 2);
  deps = m.recover_dependents(0x900, 16);
  check(deps.items.size() == 1 && deps.items[0].id == 1 &&
            deps.items[0].op == "canvas_item_add_texture_rect" && m.stats().recover_index == 2,
        "unknown texture rect notes one item and its static op");
  // Clearing and freeing an owner leave bounded stale notes until the unknown RID is freed.
  m.clear(0x300, 3);
  m.free_rid(0x300, 3);
  check(m.stats().recover_index == 2 && m.recover_dependents(0x900, 16).items.empty(),
        "known item free leaves index lifetime tied to the unknown RID");
  m.material_set_param(0x700, "other", scalar("nil", {}), 3);
  deps = m.recover_dependents(0x900, 16);
  check(deps.materials.size() == 1 && deps.materials[0].params == std::vector<std::string>({"src"}),
        "dependent evidence excludes overwritten parameters");
  auto report = m.recover_report(32);
  check(report.entries == 2 && report.peak == 2 && report.dropped == 0 &&
            report.unresolved.size() == 1 && report.unresolved[0].rid == 0x900 &&
            !report.unresolved[0].refused && report.resolved_by_adopt == 0 &&
            report.resolved_by_replace == 0,
        "notes report unresolved RID without inventing refusal or resolution");
  m.free_rid(0x900, 4);
  report = m.recover_report(32);
  check(m.stats().recover_index == 0 && report.entries == 0 && report.peak == 2 &&
            report.unresolved.empty(), "unknown RID free erases all its dependents");
  m.set_recover(false, false);
  m.material_set_param(0x700, "src", tex, 4);
  m.canvas_item_create(0x301, 4);
  m.add_texture_rect(0x301, kRect, 0x900, false, kRed, false, 4);
  check(m.stats().recover_index == 0, "disabled notes cover material and command misses");
  m.set_recover(true, false);
  m.material_set_param(0x700, "src", tex, 5);
  check(m.stats().recover_index == 1, "republish fault still records notes");
  m.reset();
  check(m.stats().recover_index == 0 && m.recover_report(32).peak == 0,
        "reset clears index and counters");
  m.material_create(0x700, 6);
  m.material_set_param(0x700, "src", tex, 6);
  check(m.stats().recover_index == 0, "reset disables recovery notes");
}

// Replay the same snapshots through the receiver's full and patch paths.
void write_test_wire(const std::string &prefix, const std::vector<Snapshot> &states, bool particles) {
  using namespace grc::rs2;
  for (bool patch : {false, true}) {
    Session session;
    session.session_id = std::string(32, '1');
    session.stream.stream_id = std::string(32, '2');
    session.stream.encoding = patch ? Encoding::Patch : Encoding::Full;
    if (particles) {
      observe_multimesh_features(&session.features);
      observe_particles_features(&session.features);
    } else {
      session.unknown_item_policy = UnknownItemPolicy::Skip;
      session.adoption.present = true;  // the pending texture is adopted at the end
    }
    session.viewport.logical_size = session.viewport.presentation_size =
        session.viewport.host_window_size = {96, 64};
    session.host_visible_rect = kRect;
    std::ofstream file(prefix + (patch ? "-patch.rs24" : "-full.rs24"), std::ios::binary);
    End end;
    const auto write = [&](const auto &bytes) {
      file.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
      end.stats.bytes_total += bytes.size();
      end.stats.max_record_bytes = std::max<uint64_t>(end.stats.max_record_bytes, bytes.size());
    };
    write(magic(session.version));
    write(encode_session(session));
    grc::rs13::Predictor predictor;
    TxMeta meta;
    meta.version = session.version;
    for (std::size_t i = 0; i < states.size(); ++i) {
      meta.seq = meta.frame = i + 1;
      meta.base_seq = patch ? i : 0;
      const auto tx = patch && i ? make_patch(states[i - 1], states[i], meta)
                                 : make_full(states[i], meta);
      write(grc::rs13::encode_transaction(tx, &predictor));
    }
    end.transactions = states.size();
    end.stats.full_transactions = patch ? 1 : states.size();
    end.stats.patch_transactions = states.size() - end.stats.full_transactions;
    write(encode_end(end));
    file.close();
    check(file.good(), "write test recording");
  }
}

// The model uses only RIDs. Each attachment appends, including a move to the same parent.
struct SkipModel {
  struct Node {
    uint64_t parent = 0;
    std::vector<uint64_t> children;
    std::vector<Color4> draws;
  };
  Mirror mirror;
  std::map<uint64_t, Node> nodes;
  std::vector<uint64_t> roots;
  Snapshot resolved;
  uint32_t highest = 0;
  uint64_t frame = 1;

  SkipModel() { skip_root(&mirror); }

  void create(uint64_t rid) {
    mirror.canvas_item_create(rid, frame);
    orphan(rid);  // an unknown parent RID may have been recycled
    nodes.emplace(rid, Node{});
  }

  void orphan(uint64_t rid) {
    for (auto &entry : nodes)
      if (entry.second.parent == rid) entry.second.parent = 0;
  }

  void detach(uint64_t rid) {
    const auto p = nodes.at(rid).parent;
    if (p != kRootCanvas && !nodes.count(p)) return;
    auto &list = p == kRootCanvas ? roots : nodes.at(p).children;
    list.erase(std::remove(list.begin(), list.end(), rid), list.end());
  }

  void release(uint64_t rid) {
    mirror.free_rid(rid, frame);
    if (nodes.count(rid)) detach(rid);
    nodes.erase(rid);
    orphan(rid);
  }

  void parent(uint64_t rid, uint64_t p) {
    for (auto a = p; nodes.count(a); a = nodes.at(a).parent)
      if (a == rid) return;  // generate only forests
    mirror.set_parent(rid, p, frame);
    detach(rid);
    nodes.at(rid).parent = p;
    if (p == kRootCanvas) roots.push_back(rid);
    if (nodes.count(p)) nodes.at(p).children.push_back(rid);
  }

  void draw(uint64_t rid) {
    auto &draws = nodes.at(rid).draws;
    draws.push_back(draws.size() % 2 ? kGreen : kRed);
    mirror.add_rect(rid, kRect, draws.back(), false, frame);
  }

  uint32_t id(uint64_t rid) const { return mirror.published_item_id(rid); }

  std::vector<uint32_t> translate(const std::vector<uint64_t> &rids) const {
    std::vector<uint32_t> result;
    for (const auto rid : rids) result.push_back(id(rid));
    return result;
  }

  // A draw and an instance parameter in the focused recording await the same texture.
  uint64_t pending_draw = 0, pending_param = 0;
  bool delivered = false;

  bool matches(const Snapshot &s) const {
    if (!s.failures.empty() || s.canvases.size() != 1 || s.canvases[0].items != translate(roots))
      return false;
    std::size_t count = 0;
    for (const auto &[rid, node] : nodes) {
      auto top = node.parent;
      while (nodes.count(top)) top = nodes.at(top).parent;
      if (top != 0 && top != kRootCanvas) {
        if (id(rid)) return false;
        continue;
      }
      ++count;
      const auto *row = item(s, id(rid));
      const auto p = node.parent;
      const auto kind = !p ? ParentKind::None : p == kRootCanvas ? ParentKind::Canvas : ParentKind::Item;
      if (!row || row->parent.kind != kind || row->parent.id != (p == kRootCanvas ? 1 : id(p)) ||
          row->children != translate(node.children) ||
          row->commands.size() != node.draws.size() + (rid == pending_draw)) return false;
      for (std::size_t i = 0; i < node.draws.size(); ++i) {
        const auto &cmd = row->commands[i];
        if (cmd.kind != CommandKind::AddRect || cmd.rect != kRect || cmd.color != node.draws[i])
          return false;
      }
      if (rid == pending_draw) {
        const auto &cmd = row->commands[node.draws.size()];
        if (delivered ? (cmd.kind != CommandKind::AddTextureRect || !cmd.has_tex || cmd.tex != 1)
                      : cmd.kind != CommandKind::Unsupported) return false;
      }
      if (rid == pending_param && delivered) {
        const auto &params = row->instance_params;
        if (params.size() != 1 || params[0].name != "paint" || !params[0].has_tex ||
            params[0].tex != 1) return false;
      }
    }
    return count == s.items.size() && nodes.size() - count == s.unknown_items.withheld_items;
  }

  Snapshot snap() {
    using namespace grc::rs2;
    auto s = mirror.snapshot(frame, frame).state;
    check_new_ids(resolved, s, highest);
    const auto full = resolve(Snapshot(), make_full(s));
    resolved = frame == 1 ? full : resolve(resolved, make_patch(resolved, s));
    check(same_state(full, s) && same_state(resolved, s) && matches(full) && matches(resolved),
          "skip: model, full and patch agree at frame " + std::to_string(frame));
    ++frame;
    return s;
  }
};

void test_skip_returns(const char *prefix) {
  SkipModel m;
  m.mirror.set_recover(true, true, true);
  std::vector<Snapshot> states;
  const auto snap = [&] { states.push_back(m.snap()); };
  const auto hide = [&](uint64_t rid) {
    m.create(rid);
    m.parent(rid, kUnknownParent);
    m.draw(rid);
  };
  uint64_t next = 500;
  const auto younger = [&] {
    m.create(next);
    m.parent(next++, kRootCanvas);
    snap();
  };

  hide(100);
  younger();
  m.parent(100, kRootCanvas);
  snap();

  hide(101);
  m.create(102);
  m.parent(102, 101);
  m.draw(102);
  younger();
  // Only part of the tree returns under fresh IDs. A new child keeps its creation ID.
  m.create(103);
  m.parent(103, 101);
  m.parent(101, 100);
  snap();
  check(m.id(103) < m.id(101) && m.id(101) < m.id(102), "skip: return in old ID order");

  hide(104);
  younger();
  m.release(kUnknownParent);
  snap();
  hide(105);
  younger();
  m.create(kUnknownParent);
  snap();
  m.release(kUnknownParent);

  hide(106);
  hide(107);
  younger();
  m.parent(107, kRootCanvas);
  snap();
  m.parent(106, kRootCanvas);
  hide(108);  // same withheld count, different set
  snap();

  const auto before = m.mirror.stats().rekeyed_items;
  m.parent(100, 108);  // enter with a published subtree
  younger();
  m.parent(100, kRootCanvas);
  snap();
  check(m.mirror.stats().rekeyed_items == before + 8, "skip: four rekeys on entry and on return");

  const auto orphan_id = m.mirror.next_item_id();
  m.release(kUnknownParent);
  snap();
  check(m.id(108) == orphan_id, "skip: fresh ID even without an intervening publication");
  const auto first = m.mirror.next_item_id();
  hide(109);
  m.parent(109, kRootCanvas);
  snap();
  check(m.id(109) == first, "skip: released before first snapshot keeps creation ID");

  // A published item and a new item need their pending owners updated on entry and return.
  m.pending_draw = 109;
  m.pending_param = 110;
  m.mirror.texture_stage_pending(0x900);
  m.mirror.add_texture_rect(109, kRect, 0x900, false, kRed, false, m.frame);
  hide(110);
  grc::rs::DecodedParam pending;
  pending.type = "rid";
  pending.tex_rid = 0x900;
  m.mirror.set_instance_shader_parameter(110, "paint", pending, m.frame);
  m.mirror.texture_stage_finished(0x900);  // refused, so the draw also has a diagnostic note
  m.parent(109, kUnknownParent);
  younger();
  m.release(kUnknownParent);
  snap();
  const auto deps = m.mirror.recover_dependents(0x900, 1);
  check(deps.items.size() == 1 && deps.items[0].id == m.id(109),
        "skip: recovery diagnostic follows the draw through both renames");
  grc::rs::PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 3), &bytes);
  m.mirror.texture_adopt(0x900, copy, bytes, grc::rs2::AdoptedContent::Current, m.frame);
  m.delivered = true;
  snap();
  if (prefix) write_test_wire(prefix, states, false);
}

void test_skip_random() {
  std::mt19937 rng(7821);
  for (int run = 0; run < 300; ++run) {
    SkipModel m;
    uint64_t next = 100;
    for (int step = 0; step < 50; ++step) {
      if (m.nodes.empty()) {
        m.create(next++);
        continue;
      }
      const auto pick = [&] { return std::next(m.nodes.begin(), rng() % m.nodes.size())->first; };
      const auto rid = pick();
      switch (rng() % 10) {
        case 0: case 1: m.create(next++); break;
        case 2: m.parent(rid, kUnknownParent); break;
        case 3: m.parent(rid, kRootCanvas); break;
        case 4: m.parent(rid, pick()); break;
        case 5: m.release(rid); break;
        case 6: m.release(kUnknownParent); break;
        case 7: m.draw(rid); break;
        default: m.snap(); break;
      }
    }
    m.snap();
  }
}

void test_recover_command_builders() {
  Mirror m;
  bind_root(&m);
  m.set_recover(true, true);
  m.canvas_item_create(0x300, 1);
  m.add_texture_rect_region(0x300, kRect, 0x901, kRect, kRed, false, false, 1);
  m.add_msdf_texture_rect_region(0x300, kRect, 0x902, kRect, kRed, 0, 4, 1, 1);
  m.add_primitive(0x300, {{0, 0}}, {kRed}, {}, 0x903, false, 1);
  for (std::uint64_t rid = 0x901; rid <= 0x903; ++rid) {
    const auto deps = m.recover_dependents(rid, 16);
    const char *ops[] = {"canvas_item_add_texture_rect_region",
                         "canvas_item_add_msdf_texture_rect_region", "canvas_item_add_primitive"};
    check(deps.items.size() == 1 && deps.items[0].op == ops[rid - 0x901],
          "each texture command builder retains its unknown RID and op");
  }
  m.add_texture_rect(0x300, kRect, 0, false, kRed, false, 1);
  m.set_canvas_texture_headless(true);
  m.add_texture_rect(0x300, kRect, 0, false, kRed, false, 1);
  m.texture_2d_placeholder_create(0x904, 1);
  m.add_texture_rect(0x300, kRect, 0x904, false, kRed, false, 1);
  check(m.stats().recover_index == 3 && m.recover_dependents(0, 16).items.empty(),
        "null, headless-canvas and known texture branches add no notes");
}

void test_pending_command_recovery() {
  using namespace grc::rs;
  Mirror m;
  bind_root(&m);
  m.set_recover(true, true, true);
  for (std::uint64_t rid : {0x900, 0x901, 0x902}) m.texture_stage_pending(rid);
  m.canvas_item_create(0x300, 1);
  m.set_parent(0x300, kRootCanvas, 1);
  m.add_texture_rect(0x300, kRect, 0x900, true, kRed, true, 1);
  m.add_texture_rect_region(0x300, kRect, 0x900, kRect, kRed, true, true, 1);
  m.add_msdf_texture_rect_region(0x300, kRect, 0x900, kRect, kRed, 2, 4, 1, 1);
  m.add_primitive(0x300, {{1, 2}}, {kRed}, {{0, 0}}, 0x900, false, 1);
  m.add_primitive(0x300, {{1, 2}}, {kRed}, {{0, 0}}, 0x900, true, 1);
  m.add_triangle_array(0x300, {0}, {{1, 2}}, {kRed}, {{0, 0}}, false, 0x900, 1, 1);
  m.add_nine_patch(0x300, kRect, kRect, 0x900, {1, 2}, {3, 4}, 1, 2, true, kRed, 1);
  m.mesh_create(0x600, 1);
  m.set_multimesh(mm_options());
  m.multimesh_create(0x700, 1);
  m.set_particles(pt_options());
  m.particles_create(0x800, 1);
  m.add_mesh(0x300, 0x600, kRootXform, kRed, 0x900, 1);
  m.add_multimesh(0x300, 0x700, 0x900, 1);
  m.add_particles(0x300, 0x800, 0x900, 1);
  // Re-record another item before the texture lands. Stale command positions must not revive.
  m.canvas_item_create(0x301, 1);
  m.set_parent(0x301, kRootCanvas, 1);
  m.add_texture_rect(0x301, kRect, 0x900, false, kRed, false, 1);
  m.clear(0x301, 2);
  m.add_rect(0x301, kRect, kGreen, false, 2);
  m.shader_create(0x400, 1);
  m.shader_set_default_texture_parameter(0x400, "paint", 0x900, 0, 1);
  m.shader_set_default_texture_parameter(0x400, "cleared", 0x900, 1, 1);
  m.shader_set_default_texture_parameter(0x400, "cleared", 0, 1, 2);
  DecodedParam pending;
  pending.type = "rid"; pending.tex_rid = 0x900;
  m.set_instance_shader_parameter(0x300, "paint", pending, 1);
  m.set_instance_shader_parameter(0x300, "cleared", pending, 1);
  m.set_instance_shader_parameter(0x300, "cleared", scalar("float", {7}), 2);
  const auto incomplete = m.snapshot(1, 2).state;
  PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 3), &bytes);
  m.texture_adopt(0x900, copy, bytes, grc::rs2::AdoptedContent::Current, 3);
  const auto complete = m.snapshot(2, 3).state;
  const auto *a = item(complete, 1);
  const CommandKind kinds[] = {CommandKind::AddTextureRect, CommandKind::AddTextureRectRegion,
      CommandKind::AddMsdfTextureRectRegion, CommandKind::AddPrimitive, CommandKind::AddPolygon,
      CommandKind::AddTriangleArray, CommandKind::AddNinePatch, CommandKind::AddMesh,
      CommandKind::AddMultimesh, CommandKind::AddParticles};
  check(a && a->commands.size() == 10, "pending commands retain every draw");
  if (a && a->commands.size() == 10) {
    for (std::size_t i = 0; i < 10; ++i)
      check(a->commands[i].kind == kinds[i] && a->commands[i].has_tex && a->commands[i].tex == 1,
            "pending commands rematerialize through the recovery index");
    check(a->commands[0].tile && a->commands[1].clip_uv && a->commands[2].msdf_outline == 2 &&
              a->commands[3].points.size() == 1 && a->commands[5].indices.size() == 1 &&
              a->commands[6].np_margin_br == grc::rs2::Point2({3, 4}),
          "pending commands preserve original arguments");
  }
  check(item(complete, 2)->commands[0].kind == CommandKind::AddRect,
        "pending recovery never revives a cleared command");
  check(item(incomplete, 1)->commands[0].kind == CommandKind::Unsupported,
        "pending recovery preserves previously captured immutable command storage");
  const auto no_unknown_texture = [](const Snapshot &s) {
    return std::none_of(s.unsupported.begin(), s.unsupported.end(), [](const auto &entry) {
      return entry.reason == UnsupportedReason::UnknownTexture;
    });
  };
  check(no_unknown_texture(complete), "recovered first snapshot has no unknown-texture");
  const auto *sh = shader(complete, 1);
  check(sh && sh->default_textures.size() == 1 && sh->default_textures[0].name == "paint" &&
            sh->default_textures[0].tex == 1,
        "pending shader defaults recover without resurrecting a cleared binding");
  check(a && a->instance_params.size() == 2 && a->instance_params[0].name == "cleared" &&
            !a->instance_params[0].has_tex && a->instance_params[1].name == "paint" &&
            a->instance_params[1].has_tex && a->instance_params[1].tex == 1,
        "pending instance parameters recover without replacing a newer value");

  // Diagnostic limits must not discard dependencies required to complete the first snapshot.
  m.clear(0x300, 4);
  // Spread the dependencies across items, respecting the independent per-item command cap.
  for (std::uint64_t rid = 0x310; rid < 0x315; ++rid) {
    m.canvas_item_create(rid, 4);
    m.set_parent(rid, kRootCanvas, 4);
    for (int i = 0; i < 820; ++i)
      m.add_texture_rect(rid, kRect, 0x901, false, kRed, false, 4);
  }
  m.texture_adopt(0x901, copy, bytes, grc::rs2::AdoptedContent::Current, 5);
  const auto many = m.snapshot(3, 5).state;
  bool recovered = no_unknown_texture(many) && m.stats().dropped_capacity == 0;
  for (std::uint32_t id = 3; id < 8; ++id) {
    const auto *dependent = item(many, id);
    recovered = recovered && dependent && dependent->commands.size() == 820 &&
        std::all_of(dependent->commands.begin(), dependent->commands.end(), [](const auto &command) {
          return command.kind == CommandKind::AddTextureRect && command.has_tex;
        });
  }
  check(recovered,
        "pending command recovery is complete beyond the diagnostic index cap");
}

void test_pending_particles_recovery() {
  using namespace grc::rs;
  Mirror m;
  pt_scene(&m);
  auto input = shader_input("shader_type particles;\n", "unsupported", "shader-mode");
  input.copy.mode = "particles";
  m.shader_create_from_code(0x600, input, 1);
  m.material_create(0x610, 1);
  m.material_set_shader(0x610, 0x600, 1);
  m.particles_call(0x900, PtOp::SetProcessMaterial, pt_i(0, 0x610), 1);
  m.set_ppm_queue(true);
  m.set_recover(true, true, true);
  for (std::uint64_t rid : {0x900, 0x901, 0x902}) m.texture_stage_pending(rid);
  m.clear(100, 2);
  m.add_particles(100, 0x900, 0x901, 2);
  // An earlier frame can consume the queue while the draw's texture is still pending.
  check(m.take_ppm_candidates().builtin.empty(), "pending particles wait for their draw texture");
  PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 3), &bytes);
  m.texture_adopt(0x901, copy, bytes, grc::rs2::AdoptedContent::Current, 3);
  const auto candidates = m.take_ppm_candidates();
  check(candidates.builtin.size() == 1 && candidates.builtin[0].pairs.size() == 1 &&
            candidates.builtin[0].pairs[0].second == 100,
        "pending particle draw recovery requeues process-material keying");
}

void test_pending_proxy_recovery() {
  using namespace grc::rs;
  Mirror m;
  m.set_viewports(true);
  bind_root(&m);
  m.set_recover(true, true, true);
  for (std::uint64_t rid : {0x900, 0x901, 0x902}) m.texture_stage_pending(rid);
  m.canvas_item_create(0x300, 1);
  m.set_parent(0x300, kRootCanvas, 1);
  m.texture_proxy_create(0x400, 0, 0, 1);
  m.add_texture_rect(0x300, kRect, 0x400, false, kRed, false, 1);
  m.texture_proxy_update(0x400, 0x900, 0, 2);
  m.unresolved_proxy_uses();
  m.proxy_node_route_result(0x400, 0, 2);  // the route tried before the queued base landed
  PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 3), &bytes);
  m.texture_adopt(0x900, copy, bytes, grc::rs2::AdoptedContent::Current, 3);
  auto uses = m.unresolved_proxy_uses();
  check(uses.size() == 1 && uses[0].proxy == 0x400,
        "pending proxy base recovery requeues the existing route");
  m.texture_proxy_update(0x400, 0x900, 0, 3);  // registry route now finds the base
  check(texture(m.snapshot(1, 3).state, 1)->status == grc::rs2::TextureStatus::Ok,
        "pending proxy resolves before first publication");
  m.texture_proxy_update(0x400, 0x901, 0, 4);
  m.texture_proxy_update(0x400, 0x902, 0, 4);  // newest pointing wins, even while unresolved
  m.unresolved_proxy_uses();
  m.proxy_node_route_result(0x400, 0, 4);
  m.texture_adopt(0x901, copy, bytes, grc::rs2::AdoptedContent::Current, 5);
  check(m.unresolved_proxy_uses().empty(), "pending proxy recovery ignores a superseded base");
  m.texture_adopt(0x902, copy, bytes, grc::rs2::AdoptedContent::Current, 6);
  uses = m.unresolved_proxy_uses();
  check(uses.size() == 1 && uses[0].proxy == 0x400,
        "pending proxy recovery preserves the newest base");
}

void test_pending_canvas_diffuse_recovery() {
  using namespace grc::rs;
  using namespace grc::rs2;
  PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 3), &bytes);
  // Direct recovery, superseded binding, and returning to the original pending RID.
  for (int rebind : {0, 1, 2, 3}) {
    Mirror m;
    bind_root(&m);
    m.set_recover(true, true, true);
    m.canvas_texture_create(0x600, 1);  // id 1
    drawing_item(&m, 100, 0x600, 1);
    m.texture_2d_create(0x501, copy, bytes, 1);  // known U, id 2
    m.texture_stage_pending(0x500);
    m.canvas_texture_set_channel(0x600, 0, 0x500, 2);
    if (rebind == 3) {
      // Changing between two unknown RIDs must update the pending binding too.
      m.texture_stage_pending(0x502);
      m.canvas_texture_set_channel(0x600, 0, 0x502, 2);
    } else if (rebind != 0) {
      m.canvas_texture_set_channel(0x600, 0, 0x501, 2);
      if (rebind == 2) m.canvas_texture_set_channel(0x600, 0, 0x500, 2);
    }
    auto before = m.snapshot(1, 2).state;
    const auto version = texture(before, 1)->version;
    const auto adopted = m.texture_adopt(0x500, copy, bytes, AdoptedContent::Current, 3);
    auto after = m.snapshot(2, 3).state;
    const auto *canvas = texture(after, 1);
    if (rebind == 1) {
      check(canvas && canvas->status == TextureStatus::Ok && canvas->canvas.has_diffuse &&
                canvas->canvas.diffuse == 2 && canvas->version == version,
            "pending canvas diffuse recovery preserves a newer known binding");
    } else if (rebind == 3) {
      check(canvas && canvas->status == TextureStatus::Unsupported &&
                canvas->reason == TextureReason::UnknownTexture &&
                !canvas->canvas.has_diffuse && canvas->version == version,
            "pending canvas diffuse recovery preserves a newer unknown binding");
      const auto latest = m.texture_adopt(0x502, copy, bytes, AdoptedContent::Current, 4);
      after = m.snapshot(3, 4).state;
      canvas = texture(after, 1);
      check(canvas && canvas->status == TextureStatus::Ok && canvas->canvas.has_diffuse &&
                canvas->canvas.diffuse == latest.published_id && canvas->version == version + 1,
            "pending canvas diffuse recovery resolves the newest unknown binding");
    } else {
      check(canvas && canvas->kind == TextureKind::Canvas && canvas->status == TextureStatus::Ok &&
                !canvas->has_reason && canvas->canvas.has_diffuse &&
                canvas->canvas.diffuse == adopted.published_id && canvas->version == version + 1,
            rebind == 0 ? "pending canvas diffuse recovers before first publication"
                        : "pending canvas diffuse recovers after rebinding to the same RID");
    }
    const auto report = m.recover_report(32);
    check(report.entries == 0 && report.peak == 0 && report.resolved_by_adopt == 0 &&
              report.materials == 0 && report.params == 0 && report.unresolved.empty(),
          "pending canvas diffuse scheduling does not change refusal diagnostics");
  }
  for (bool recreate : {false, true}) {
    Mirror m;
    bind_root(&m);
    m.set_recover(true, true, true);
    m.canvas_texture_create(0x600, 1);
    drawing_item(&m, 100, 0x600, 1);  // keeps the freed canvas as a tombstone
    m.texture_stage_pending(0x500);
    m.canvas_texture_set_channel(0x600, 0, 0x500, 2);
    m.free_rid(0x600, 3);
    if (recreate) m.canvas_texture_create(0x600, 3);
    m.texture_adopt(0x500, copy, bytes, AdoptedContent::Current, 4);
    const auto snapshot = m.snapshot(1, 4).state;
    const auto *freed = texture(snapshot, 1);
    check(freed && freed->status == TextureStatus::Freed && !freed->has_canvas,
          "pending canvas diffuse recovery never revives a freed canvas");
    if (recreate) {
      drawing_item(&m, 101, 0x600, 4);
      const auto current = m.snapshot(2, 4).state;
      const auto *replacement = texture(current, 2);
      check(replacement && replacement->status == TextureStatus::Ok &&
                replacement->version == 1 && !replacement->canvas.has_diffuse,
            "pending canvas diffuse recovery ignores a recycled canvas RID");
    }
  }
  for (int channel : {0, 1, 2}) {
    Mirror m;
    bind_root(&m);
    m.set_recover(true, true, true);
    m.canvas_texture_create(0x600, 1);
    drawing_item(&m, 100, 0x600, 1);
    m.texture_stage_pending(0x500);
    m.canvas_texture_set_channel(0x600, 0, 0x500, 2);
    if (channel) m.canvas_texture_set_channel(0x600, channel, 0x501, 2);
    const auto before = m.recover_report(32);
    m.texture_stage_finished(0x500);  // readback refused
    auto snapshot = m.snapshot(1, 2).state;
    const auto *canvas = texture(snapshot, 1);
    check(canvas && canvas->status == TextureStatus::Unsupported && !canvas->canvas.has_diffuse &&
              canvas->reason == (channel ? TextureReason::CanvasTextureChannel
                                        : TextureReason::UnknownTexture),
          "refused staged diffuse stays unsupported with channel reason precedence");
    const auto refused = m.recover_report(32);
    check(refused.entries == before.entries && refused.peak == before.peak &&
              refused.unresolved.size() == before.unresolved.size() && refused.dropped == before.dropped,
          "refused canvas diffuse adds no refusal diagnostics");
    const auto version = canvas->version;
    m.set_recover(true, true);  // first publication disables staged command recovery
    const auto adopted = m.texture_adopt(0x500, copy, bytes, AdoptedContent::Current, 3);
    snapshot = m.snapshot(2, 3).state;
    canvas = texture(snapshot, 1);
    check(canvas && canvas->canvas.has_diffuse && canvas->canvas.diffuse == adopted.published_id &&
              canvas->version == version + 1 &&
              canvas->status == (channel ? TextureStatus::Unsupported : TextureStatus::Ok) &&
              (!channel || canvas->reason == TextureReason::CanvasTextureChannel),
          "later adoption repairs a refused diffuse while preserving normal/specular refusal");
    const auto recovered = m.recover_report(32);
    check(recovered.entries == 0 && recovered.peak == 0 && recovered.resolved_by_adopt == 0 &&
              recovered.unresolved.empty(),
          "canvas-only refusal recovery leaves refusal counters unchanged");
  }
}

void test_recover_adoption() {
  using namespace grc::rs;
  using namespace grc::rs2;
  Mirror m;
  bind_root(&m);
  m.set_recover(true, true);
  m.material_create(0x700, 1);
  DecodedParam tex;
  tex.type = "rid";
  tex.tex_rid = 0x900;
  m.material_set_param(0x700, "src", tex, 1);
  const auto before = m.snapshot(1, 1).state;
  PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 3), &bytes);
  const auto info = m.texture_adopt(0x900, copy, bytes, AdoptedContent::Current, 2);
  const auto after = m.snapshot(2, 2).state;
  const auto *mat = material(after, 1);
  check(info.published_id == 1 && info.materials == 1 && info.params == 1 &&
            !info.republish_skipped, "adoption returns published id and republished counts");
  check(mat != nullptr && mat->version == material(before, 1)->version + 1 &&
            mat->status == MaterialStatus::Ok && mat->params.size() == 1 &&
            mat->params[0].name == "src" && mat->params[0].type == VariantType::Rid &&
            mat->params[0].n == 1 && mat->params[0].has_tex && mat->params[0].tex == 1 &&
            mat->params[0].floats.empty(), "adoption republishes material with resolved wire parameter");
  const auto patch = make_patch(before, after);
  check(patch.materials.size() == 1 && patch.materials[0].id == 1,
        "resolved material is marked for the next patch");
  auto report = m.recover_report(32);
  check(report.entries == 0 && report.resolved_by_adopt == 1 && report.materials == 1 &&
            report.params == 1 && m.recover_dependents(0x900, 16).materials.empty(),
        "adoption clears retained unknown RID and counts resolution once");
  const auto epoch = m.epoch();
  const auto duplicate = m.texture_adopt(0x900, copy, bytes, AdoptedContent::Current, 3);
  const auto zero = m.texture_adopt(0, copy, bytes, AdoptedContent::Current, 3);
  check(duplicate.published_id == 0 && zero.published_id == 0 && m.epoch() == epoch &&
            m.recover_report(32).resolved_by_adopt == 1, "duplicate and null adoptions change nothing");
  m.material_create(0x701, 3);
  tex.tex_rid = 0x901;
  m.material_set_param(0x701, "src", tex, 3);
  m.snapshot(3, 3);
  m.canvas_texture_adopt(0x901, 0x900, 0, 0, 0, 0, 4);
  const auto canvas = m.snapshot(4, 4).state;
  check(material(canvas, 2)->status == MaterialStatus::Ok &&
            material(canvas, 2)->params[0].tex == 2 &&
            m.recover_report(32).resolved_by_adopt == 2,
        "canvas adoption resolves after its texture-table insert");
}

void test_recover_replace() {
  using namespace grc::rs;
  using namespace grc::rs2;
  for (bool republish : {true, false}) {
    Mirror m;
    bind_root(&m);
    m.set_recover(true, republish);
    DecodedParam tex;
    tex.type = "rid";
    tex.tex_rid = 0x900;
    for (std::uint64_t rid : {0x700, 0x701}) {
      m.material_create(rid, 1);
      m.material_set_param(rid, "src", tex, 1);
    }
    m.material_set_param(0x700, "other", tex, 1);
    m.canvas_item_create(100, 1);
    m.add_texture_rect(100, kRect, 0x900, false, kRed, false, 1);
    const auto before = m.snapshot(1, 1).state;
    PayloadPtr bytes;
    const auto copy = rgba8_copy(4, 4, fill(4, 4, 7), &bytes);
    m.texture_2d_create(0x901, copy, bytes, 2);
    RecoverInfo info;
    check(m.texture_replace_recover(0x900, 0x901, 2, &info), "unknown target recovers from known by-texture");
    const auto after = m.snapshot(2, 2).state;
    const auto *t = texture(after, info.published_id);
    check(info.published_id == 2 && t != nullptr && t->hash == copy.hash &&
              t->status == TextureStatus::Ok && t->version == 1 &&
              t->origin == Origin::Adopted && t->adopted_content == AdoptedContent::Current &&
              !m.knows_texture(0x901) && texture(after, 1) == nullptr,
          "recovery copies content, mints adopted target and retires by-texture");
    const auto report = m.recover_report(32);
    if (republish) {
      check(info.materials == 2 && info.params == 3 && !info.republish_skipped &&
                report.entries == 0 && report.resolved_by_replace == 1 &&
                report.materials == 2 && report.params == 3,
            "two materials and an item resolve once per RID and erase all dependents");
      check(material(after, 1)->status == MaterialStatus::Ok &&
                material(after, 1)->version == material(before, 1)->version + 1 &&
                material(after, 2)->version == material(before, 2)->version + 1 &&
                material(after, 1)->params.size() == 2,
            "multiple resolved parameters bump each material version once");
    } else {
      check(info.materials == 0 && info.params == 0 && info.republish_skipped &&
                report.entries == 3 && report.resolved_by_replace == 0 &&
                report.republish_skipped_fault == 1 && report.unresolved.size() == 1,
            "republish fault preserves the index and records the skipped call");
      check(material(after, 1)->status == MaterialStatus::Unsupported &&
                material(after, 1)->version == material(before, 1)->version &&
                material(after, 2)->version == material(before, 2)->version,
            "republish fault leaves material parameters and versions unchanged");
    }
    check(item(after, 1)->commands[0].kind == CommandKind::Unsupported,
          "item recovery waits for the engine to re-record commands");
  }
}

void test_recover_replace_noops_and_stale() {
  using namespace grc::rs;
  using namespace grc::rs2;
  Mirror m, control;
  PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 9), &bytes);
  for (Mirror *mirror : {&m, &control}) {
    bind_root(mirror);
    mirror->texture_2d_placeholder_create(0x900, 1);
    mirror->texture_2d_create(0x901, copy, bytes, 1);
  }
  RecoverInfo out{99, 98, 97, true};
  const auto epoch = m.epoch();
  check(!m.texture_replace_recover(0x900, 0x901, 2, &out) && m.epoch() == epoch &&
            out.published_id == 99, "known target returns false without changing output or epoch");
  check(!m.texture_replace_recover(0x902, 0x903, 2, &out) &&
            !m.texture_replace_recover(0x901, 0x901, 2, &out) && m.epoch() == epoch,
        "unknown by-texture and self-replace change nothing");
  m.set_omit_op("texture_replace", 2);
  check(!m.texture_replace_recover(0x902, 0x901, 2, &out) && m.epoch() == epoch &&
            m.stats().dropped_omit_op == 0 && m.knows_texture(0x901),
        "omitted recovery does not mutate either texture or omit counter");
  m.set_omit_op("", 0);
  m.texture_replace(0x900, 0x901, 2);
  control.texture_replace(0x900, 0x901, 2);
  check(encode_transaction(make_full(m.snapshot(2, 2).state)) ==
            encode_transaction(make_full(control.snapshot(2, 2).state)),
        "known-target fallback keeps the original replace snapshot byte-identical");

  m.set_recover(true, true);
  DecodedParam tex;
  tex.type = "rid";
  tex.tex_rid = 0x904;
  m.material_create(0x700, 3);
  m.material_create(0x701, 3);
  m.material_set_param(0x700, "src", tex, 3);
  m.material_set_param(0x701, "src", tex, 3);
  tex.tex_rid = 0x900;
  m.material_set_param(0x700, "src", tex, 3);
  m.free_rid(0x701, 3);
  const auto before = m.snapshot(3, 3).state;
  const auto stale = m.texture_adopt(0x904, copy, bytes, AdoptedContent::Creation, 4);
  const auto after = m.snapshot(4, 4).state;
  check(stale.materials == 0 && stale.params == 0 && m.recover_report(32).entries == 0 &&
            material(after, 1)->version == material(before, 1)->version &&
            material(after, 1)->params[0].tex == 1,
        "overwritten parameters and freed material owners are skipped");
  m.texture_adopt(0x905, copy, bytes, AdoptedContent::Creation, 5);
  RecoverInfo adopted;
  check(m.texture_replace_recover(0x906, 0x905, 5, &adopted),
        "recovery also accepts an adopted by-texture without dependents");
  check(texture(m.snapshot(5, 5).state, adopted.published_id)->adopted_content ==
            AdoptedContent::Creation && adopted.materials == 0 && adopted.params == 0,
        "adopted by-texture preserves its content trust");
}

// An image-only recovery, the replacement of a target the mirror never saw, registers no texture
// for a RID that cannot name one.
void test_recover_image_only_targets() {
  using namespace grc::rs;
  PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 9), &bytes);
  const std::pair<std::uint64_t, const char *> targets[] = {
      {0, "a null target is not registered"},
      {0x910, "a canvas is not registered"},
      {0x911, "a viewport is not registered"}};
  for (const auto &[target, what] : targets) {
    Mirror m;  // one each: a registration consumes the source
    m.set_viewports(true);
    m.texture_2d_create(0x901, copy, bytes, 1);
    m.canvas_create(0x910, 1);
    m.viewport_create(0x911, 1);
    const auto epoch = m.epoch();
    RecoverInfo out;
    check(!m.texture_replace_recover(target, 0x901, 2, &out, true) && m.epoch() == epoch &&
              m.knows_texture(0x901),
          what);
    check(m.texture_replace_recover(0x912, 0x901, 2, &out, true), "an unknown target registers");
  }
}

void test_recover_index_bounds() {
  using namespace grc::rs;
  Mirror m;
  bind_root(&m);
  m.set_recover(true, true);
  DecodedParam tex;
  tex.type = "rid";
  tex.n = 1;
  tex.tex_rid = 0x900;
  for (std::size_t i = 0; i <= kRecoverIndexMaxEntries; ++i) {
    m.material_create(0x10000 + i, 1);
    m.material_set_param(0x10000 + i, "src", tex, 1);
  }
  auto report = m.recover_report(32);
  check(report.entries == 4096 && report.peak == 4096 && report.dropped == 1 &&
            m.stats().recover_index == 4096,
        "4097th dependent is dropped without growing index");
  m.material_set_param(0x10000, "src", tex, 2);
  check(m.recover_report(32).dropped == 1, "duplicate at capacity is not a dropped note");
  auto deps = m.recover_dependents(0x900, 100);
  check(deps.materials.size() == 16 && deps.more == 4080,
        "dependent evidence is capped per kind");
  deps = m.recover_dependents(0x900, 0);
  check(deps.materials.empty() && deps.more == 4096, "zero evidence cap counts omissions");
  report = m.recover_report(0);
  check(report.unresolved.empty() && report.unresolved_more == 1,
        "zero unresolved cap counts omitted RIDs");
  m.free_rid(0x900, 3);
  check(m.stats().recover_index == 0 && m.recover_report(32).peak == 4096,
        "erasure subtracts all bounded dependents and preserves peak");
  for (std::uint64_t i = 0; i < 40; ++i) {
    tex.tex_rid = 0x20000 + i;
    m.material_set_param(0x10000, "p" + std::to_string(i), tex, 4);
  }
  report = m.recover_report(100);
  check(report.entries == 40 && report.unresolved.size() == 32 && report.unresolved_more == 8,
        "unresolved report is capped at 32 RIDs");
}

// --- resource reference counts ------------------------------------------------

// A freed resource of each kind stays as a tombstone while something names it, and leaves with its
// last holder, whether the holder re-records, changes its binding or is freed.
void test_reference_tombstones() {
  using Op = Mirror::ParticlesOp;
  grc::rs::PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 7), &bytes);
  for (const bool free_item : {false, true}) {
    Mirror m;
    bind_root(&m);
    m.set_multimesh(mm_options());
    Mirror::ParticlesOptions pt;
    pt.enabled = true;
    m.set_particles(pt);
    m.canvas_item_create(100, 1);
    m.set_parent(100, kRootCanvas, 1);
    m.texture_2d_create(0x500, copy, bytes, 1);
    m.mesh_create(0x600, 1);
    m.multimesh_create(0x700, 1);
    m.particles_create(0x800, 1);
    m.add_texture_rect(100, kRect, 0x500, false, kRed, false, 1);
    m.add_mesh(100, 0x600, kRootXform, kRed, 0, 1);
    m.add_multimesh(100, 0x700, 0, 1);
    m.add_particles(100, 0x800, 0, 1);
    m.snapshot(1, 1);
    for (const uint64_t rid : {0x500, 0x600, 0x700, 0x800}) {
      m.free_rid(rid, 2);
    }
    Snapshot s = m.snapshot(2, 2).state;
    check(texture(s, 1) != nullptr && texture(s, 1)->status == grc::rs2::TextureStatus::Freed &&
              mesh(s, 1) != nullptr && mesh(s, 1)->status == grc::rs2::MeshStatus::Freed &&
              s.multimeshes.size() == 1 && s.particles.size() == 1,
          "a freed resource an item names stays as a tombstone (all four kinds)");
    // The recycled RIDs are new objects: naming them leaves the tombstones' holders alone.
    m.texture_2d_create(0x500, copy, bytes, 3);
    m.mesh_create(0x600, 3);
    m.multimesh_create(0x700, 3);
    m.particles_create(0x800, 3);
    if (free_item) {
      m.free_rid(100, 3);
    } else {
      m.clear(100, 3);
    }
    s = m.snapshot(3, 3).state;
    check(texture(s, 1) == nullptr && mesh(s, 1) == nullptr && s.multimeshes.empty() &&
              s.particles.empty() && texture(s, 2) != nullptr && mesh(s, 2) != nullptr,
          "the tombstones leave with their last holder; the recycled RIDs stay");
    // The holders other than commands: a multimesh and a draw pass keep a mesh.
    m.multimesh_set_mesh(0x700, 0x600, 4);
    Mirror::ParticlesArgs args;
    args.i = 1;
    m.particles_call(0x800, Op::SetDrawPasses, args, 4);
    args.i = 0;
    args.rid = 0x600;
    m.particles_call(0x800, Op::SetDrawPassMesh, args, 4);
    m.free_rid(0x600, 4);
    m.multimesh_free(0x700, 4);
    s = m.snapshot(4, 4).state;
    check(mesh(s, 2) != nullptr && mesh(s, 2)->status == grc::rs2::MeshStatus::Freed,
          "a draw pass keeps its freed mesh after the multimesh naming it is gone");
    args.i = 0;
    args.rid = 0;
    m.particles_call(0x800, Op::SetDrawPasses, args, 5);
    s = m.snapshot(5, 5).state;
    check(mesh(s, 2) == nullptr, "dropping the draw pass drops the mesh");
    check(m.reference_count_difference().empty(), m.reference_count_difference());
  }
}

// Under rerecord-stale the published list replaces a re-record that names other resources, so the
// references are the published list's again.
void test_reference_counts_stale_rerecord() {
  grc::rs::PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 5), &bytes);
  Mirror m;
  bind_root(&m);
  Mirror::V11Options v11;
  v11.rerecord_stale = true;
  m.set_v11(v11);
  m.texture_2d_create(0x500, copy, bytes, 1);
  m.texture_2d_create(0x501, copy, bytes, 1);
  drawing_item(&m, 100, 0x500, 1);
  m.snapshot(1, 1);
  m.clear(100, 2);
  m.add_texture_rect(100, kRect, 0x501, false, kRed, false, 2);
  const Snapshot s = m.snapshot(2, 2).state;
  check(item(s, 1)->commands[0].tex == 1, "rerecord-stale keeps the list naming the first texture");
  const std::string diff = m.reference_count_difference();
  check(diff.empty(), "the counts follow the list that was kept: " + diff);
}

// Every way the mirror changes what names a resource, in random order over small RID pools, so
// RIDs recycle and holders outlive what they name. The counts are compared with a full recount
// after every step.
void test_reference_counts_randomized() {
  using Op = Mirror::ParticlesOp;
  grc::rs::PayloadPtr bytes;
  const auto copy = rgba8_copy(4, 4, fill(4, 4, 9), &bytes);
  for (uint32_t seed = 1; seed <= 8; ++seed) {
    std::mt19937 random(seed);
    const auto pick = [&random](uint32_t n) { return static_cast<uint32_t>(random() % n); };
    const bool recover = seed % 2 == 0;
    Mirror m;
    const auto arm = [&m, recover, seed] {
      bind_root(&m);
      m.set_unknown_item_policy(grc::rs2::UnknownItemPolicy::Skip);
      m.set_multimesh(mm_options());
      Mirror::ParticlesOptions pt;
      pt.enabled = true;
      m.set_particles(pt);
      m.set_viewports(true);
      if (recover) {
        m.set_recover(true, true, true);
      }
      Mirror::V11Options v11;
      v11.rerecord_stale = seed % 4 == 3;
      m.set_v11(v11);
    };
    arm();
    // RID 0 (none) and RIDs nothing created are in reach of every argument.
    const auto item_rid = [&pick] { return 0x100u + pick(7); };
    const auto tex_rid = [&pick] { return pick(12) == 0 ? 0u : 0x500u + pick(9); };
    const auto mesh_rid = [&pick] { return pick(12) == 0 ? 0u : 0x600u + pick(4); };
    const auto mm_rid = [&pick] { return 0x700u + pick(4); };
    const auto pt_rid = [&pick] { return pick(12) == 0 ? 0u : 0x800u + pick(4); };
    const auto mat_rid = [&pick] { return 0x900u + pick(3); };
    const auto shader_rid = [&pick] { return 0xA00u + pick(3); };
    const auto vp_rid = [&pick] { return 0xB00u + pick(3); };
    const auto name = [&pick] { return std::string(1, static_cast<char>('a' + pick(3))); };
    const auto value = [&pick, &tex_rid] {
      grc::rs::DecodedParam v;
      const uint32_t kind = pick(8);
      v.type = kind == 0 ? "nil" : kind == 1 ? "float" : kind == 2 ? "string" : "rid";
      v.n = 1;
      if (kind == 1) {
        v.f = {0.5};
      } else if (kind == 2) {
        v.status = "unsupported";
        v.reason = "param-type";
      } else if (kind > 2) {
        v.tex_rid = tex_rid();
      }
      return v;
    };
    std::string diff;
    uint64_t frame = 1;
    uint32_t op = 0;
    for (uint32_t step = 0; step < 6000 && diff.empty(); ++step) {
      op = pick(46);
      switch (op) {
        case 0: case 1: {
          const uint64_t rid = item_rid();
          if (!m.knows_item(rid)) m.canvas_item_create(rid, frame);
          m.set_parent(rid, pick(3) == 0 ? item_rid() + 0x4000u : kRootCanvas, frame);
          break;
        }
        case 2: m.free_rid(item_rid(), frame); break;
        case 3: case 4: case 5: m.clear(item_rid(), frame); break;
        case 6: m.add_texture_rect(item_rid(), kRect, tex_rid(), false, kRed, false, frame); break;
        case 7:
          m.add_texture_rect_region(item_rid(), kRect, tex_rid(), kRect, kRed, false, false, frame);
          break;
        case 8:
          m.add_msdf_texture_rect_region(item_rid(), kRect, tex_rid(), kRect, kRed, 0, 4, 1, frame);
          break;
        case 9:
          m.add_primitive(item_rid(), {{0, 0}, {1, 0}, {0, 1}}, {kRed}, {}, tex_rid(), pick(2) == 0,
                          frame);
          break;
        case 10: case 11:
          m.add_mesh(item_rid(), mesh_rid(), kRootXform, kRed, tex_rid(), frame);
          break;
        case 12: case 13: m.add_multimesh(item_rid(), mm_rid(), tex_rid(), frame); break;
        case 14: case 15: m.add_particles(item_rid(), pt_rid(), tex_rid(), frame); break;
        case 16: m.add_rect(item_rid(), kRect, kRed, false, frame); break;
        case 17: m.texture_2d_create(tex_rid(), copy, bytes, frame); break;
        case 18: m.canvas_texture_create(0x500u + pick(9), frame); break;
        case 19:
          m.canvas_texture_adopt(tex_rid(), tex_rid(), 0, 0, 0, 0, frame);
          break;
        case 20: case 21:
          m.canvas_texture_set_channel(tex_rid(), static_cast<int32_t>(pick(2)), tex_rid(), frame);
          break;
        case 22: m.texture_adopt(tex_rid(), copy, bytes, grc::rs2::AdoptedContent::Current, frame); break;
        case 23: m.texture_replace(tex_rid(), tex_rid(), frame); break;
        case 24: {
          grc::rs::RecoverInfo info;
          m.texture_replace_recover(0x500u + pick(9), tex_rid(), frame, &info);
          break;
        }
        case 25: m.texture_stage_pending(0x500u + pick(9)); break;
        case 26: case 27: m.free_rid(tex_rid(), frame); break;
        case 28: m.mesh_create(mesh_rid(), frame); break;
        case 29: m.free_rid(mesh_rid(), frame); break;
        case 30: m.multimesh_create(mm_rid(), frame); break;
        case 31: {
          Mirror::MultimeshAdopt a;
          a.mesh = mesh_rid();
          m.multimesh_adopt(mm_rid(), a, frame);
          break;
        }
        case 32: m.multimesh_set_mesh(mm_rid(), mesh_rid(), frame); break;
        case 33:
          if (pick(2) == 0) {
            m.multimesh_free(mm_rid(), frame);
          } else {
            m.free_rid(mm_rid(), frame);
          }
          break;
        case 34:
          if (pick(2) == 0) {
            m.particles_create(pt_rid(), frame);
          } else {
            Mirror::ParticlesAdopt a;
            a.passes = {mesh_rid(), mesh_rid()};
            a.subemitter = pt_rid();
            a.floats.assign(31, 0.0f);
            m.particles_adopt(pt_rid(), a, frame);
          }
          break;
        case 35:
          if (pick(2) == 0) {
            m.particles_free(pt_rid(), frame);
          } else {
            m.free_rid(pt_rid(), frame);
          }
          break;
        case 36: case 37: {
          Mirror::ParticlesArgs args;
          const uint32_t which = pick(3);
          args.i = pick(3);
          args.rid = which == 0 ? pt_rid() : which == 1 ? mesh_rid() : 0;
          m.particles_call(pt_rid(), which == 0   ? Op::SetSubemitter
                                     : which == 1 ? Op::SetDrawPassMesh
                                                  : Op::SetDrawPasses,
                           args, frame);
          break;
        }
        case 38:
          m.material_create(mat_rid(), frame);
          m.shader_create(shader_rid(), frame);
          break;
        case 39: case 40: m.material_set_param(mat_rid(), name(), value(), frame); break;
        case 41: m.set_instance_shader_parameter(item_rid(), name(), value(), frame); break;
        case 42:
          m.shader_set_default_texture_parameter(shader_rid(), name(), tex_rid(), 0, frame);
          break;
        case 43: m.free_rid(pick(2) == 0 ? mat_rid() : shader_rid(), frame); break;
        case 44: {
          const uint32_t which = pick(7);
          if (which == 0) {
            m.viewport_create(vp_rid(), frame);
          } else if (which == 1) {
            m.free_rid(vp_rid(), frame);
          } else if (which == 2) {
            m.texture_proxy_create(0x500u + pick(9), tex_rid(), pick(2) == 0 ? vp_rid() : 0, frame);
          } else if (which == 3) {
            m.texture_proxy_update(tex_rid(), tex_rid(), pick(2) == 0 ? vp_rid() : 0, frame);
          } else if (which == 4) {
            m.adopt_proxy(tex_rid(), tex_rid(), vp_rid(), frame);
          } else if (which == 5) {
            m.proxy_node_route_result(tex_rid(), vp_rid(), frame);
          } else {
            Mirror::AdoptedViewport v;
            v.rid = vp_rid();
            v.default_proxy = tex_rid();
            m.adopt_viewport(v, frame);
          }
          break;
        }
        default:
          if (pick(40) == 0) {
            arm();  // the ids restart, and nothing of the old session is counted
          } else {
            m.snapshot(frame, frame);
            ++frame;
          }
          break;
      }
      diff = m.reference_count_difference();
    }
    check(diff.empty(), "reference counts equal the full scan (seed " + std::to_string(seed) +
                            ", after op " + std::to_string(op) + "): " + diff);
    m.reset();
    check(m.reference_count_difference().empty(), "reset leaves no counted reference");
  }
}

// --- repeated layers ------------------------------------------------------------
// The model states the engine's rule with whole transforms: a copy draws each command at
// final(item), moved by the source's final basis times the copy's offset, times the command's own
// transform. The published list is played as a receiver plays it.
using RepeatXf = Xform;

RepeatXf xf_mul(const RepeatXf &a, const RepeatXf &b) {
  return {a[0] * b[0] + a[2] * b[1],        a[1] * b[0] + a[3] * b[1],
          a[0] * b[2] + a[2] * b[3],        a[1] * b[2] + a[3] * b[3],
          a[0] * b[4] + a[2] * b[5] + a[4], a[1] * b[4] + a[3] * b[5] + a[5]};
}

constexpr RepeatXf kXfIdentity = {1, 0, 0, 1, 0, 0};
RepeatXf xf_move(float x, float y) { return {1, 0, 0, 1, x, y}; }

struct RepeatCmd {
  enum Kind { Draw, SetTransform, ClipIgnore } kind = Draw;
  float tag = 0;  // Draw: the rect's width
  RepeatXf xform = kXfIdentity;
  bool flag = false;
};
RepeatCmd rc_draw(float tag) { return {RepeatCmd::Draw, tag, kXfIdentity, false}; }
RepeatCmd rc_xform(const RepeatXf &x) { return {RepeatCmd::SetTransform, 0, x, false}; }
RepeatCmd rc_clip(bool ignore) { return {RepeatCmd::ClipIgnore, 0, kXfIdentity, ignore}; }

struct RepeatDrawn {
  float tag;
  RepeatXf at;
  bool unclipped;
};

constexpr uint64_t kOnCanvas = 0;
constexpr uint64_t kNowhere = 1;

struct RepeatModel {
  struct Node {
    uint32_t id = 0;
    uint64_t parent = kOnCanvas;
    RepeatXf xform = kXfIdentity;
    float x = 0, y = 0;
    int times = 0;
    bool mirroring = false;
    std::vector<RepeatCmd> cmds;
    bool group = false, copy = false, identity = false;
    bool repeats() const { return times > 0 && (x != 0 || y != 0); }
  };
  Mirror m;
  std::map<uint64_t, Node> nodes;
  uint32_t next_id = 1;
  uint64_t frame = 1;
  uint64_t seq = 0;
  std::size_t cap = 0;
  Snapshot last;

  explicit RepeatModel(std::size_t max_commands = 4096) : cap(max_commands) {
    bind_root(&m);
    m.set_caps(1000, max_commands);
    m.set_hc_shadow(true);
  }
  void create(uint64_t rid, uint64_t parent = kOnCanvas) {
    m.canvas_item_create(rid, frame);
    nodes[rid].id = next_id++;
    set_parent(rid, parent);
  }
  void set_parent(uint64_t rid, uint64_t parent) {
    nodes[rid].parent = parent;
    m.set_parent(rid, parent == kOnCanvas ? kRootCanvas : parent == kNowhere ? 0 : parent, frame);
  }
  void xform(uint64_t rid, const RepeatXf &x) {
    nodes[rid].xform = x;
    m.set_transform(rid, x, frame);
  }
  void repeat(uint64_t rid, float x, float y, int times) {
    if (times >= 0) {
      Node &n = nodes[rid];
      const bool on = times > 0 && (x != 0 || y != 0);
      n.x = on ? x : 0;
      n.y = on ? y : 0;
      n.times = on ? times : 0;
      n.mirroring = false;
    }
    m.canvas_set_item_repeat(rid, x, y, times, frame);
  }
  void mirroring(uint64_t rid, float x, float y) {
    Node &n = nodes[rid];
    if (n.parent == kOnCanvas) {
      const bool on = x != 0 || y != 0;
      n.x = x;
      n.y = y;
      n.times = on ? 1 : 0;
      n.mirroring = on;
    }
    m.canvas_set_item_mirroring(kRootCanvas, rid, x, y, frame);
  }
  void record(uint64_t rid, const std::vector<RepeatCmd> &cmds) {
    nodes[rid].cmds = cmds;
    m.clear(rid, frame);
    for (const RepeatCmd &c : cmds) {
      if (c.kind == RepeatCmd::Draw) {
        m.add_rect(rid, {1, 2, c.tag, 4}, kRed, false, frame);
      } else if (c.kind == RepeatCmd::SetTransform) {
        m.add_set_transform(rid, c.xform, frame);
      } else {
        m.add_clip_ignore(rid, c.flag, frame);
      }
    }
  }
  void group(uint64_t rid, bool on) {
    nodes[rid].group = on;
    m.set_canvas_group_mode(rid, on ? 1 : 0, 10, false, 0, false, frame);
  }
  void backbuffer(uint64_t rid, bool on) {
    nodes[rid].copy = on;
    m.set_copy_to_backbuffer(rid, on, {0, 0, 8, 8}, frame);
  }
  void identity(uint64_t rid, bool on) {
    nodes[rid].identity = on;
    m.set_use_identity_transform(rid, on, frame);
  }
  void free(uint64_t rid) {
    for (auto &entry : nodes) {
      if (entry.second.parent == rid) entry.second.parent = kNowhere;
    }
    nodes.erase(rid);
    m.free_rid(rid, frame);
  }
  const Node *up(const Node &n) const {
    return n.parent == kOnCanvas || n.parent == kNowhere ? nullptr : &nodes.at(n.parent);
  }
  RepeatXf final_of(const Node &n) const {
    const Node *parent = up(n);
    return parent ? xf_mul(final_of(*parent), n.xform) : n.xform;
  }
  // What the engine draws for `n`; `refused`: the capture publishes it once and says so.
  std::vector<RepeatDrawn> expected(const Node &n, bool *refused, bool *mirrored) const {
    const Node *source = &n;
    while (source != nullptr && !source->repeats()) source = up(*source);
    // An item with the identity transform is drawn without its ancestors'; its children still get
    // the composed one. The source's own becomes the camera's.
    const bool identity = n.identity || (source != nullptr && source->identity);
    bool grouped = false;
    for (const Node *at = &n; at != nullptr; at = up(*at)) grouped = grouped || at->group;
    *refused = false;
    *mirrored = false;
    std::vector<std::array<float, 2>> offsets = {{0, 0}};
    const bool draws_empty = n.copy || n.group;
    if (source != nullptr) {
      bool ends = false;
      std::size_t clips = 0;
      for (const RepeatCmd &c : n.cmds) {
        if (c.kind == RepeatCmd::ClipIgnore) {
          ++clips;
          ends = c.flag;
        }
      }
      // In 64 bits, and by division: times can be INT_MAX on both axes.
      const uint64_t along_x = source->x != 0 ? static_cast<uint64_t>(source->times) + 1 : 1;
      const uint64_t along_y = source->y != 0 ? static_cast<uint64_t>(source->times) + 1 : 1;
      const uint64_t copies = along_x * along_y;
      const uint64_t first = n.cmds.size() + 1;
      const uint64_t later = first - (ends ? clips : 0);
      const bool kind = n.copy || grouped || identity;
      const bool long_list = !n.cmds.empty() && (first > cap || copies - 1 > (cap - first) / later);
      *refused = kind ? (!n.cmds.empty() || draws_empty) : long_list;
      *mirrored = source->mirroring;
      // R: the basis below the source, through the item.
      RepeatXf below = kXfIdentity;
      for (const Node *at = &n; at != source; at = up(*at)) below = xf_mul(at->xform, below);
      const bool singular = below[0] * below[3] - below[1] * below[2] == 0;
      // With no commands there is nothing to draw, whatever `times` is.
      if (!*refused && !singular && !n.cmds.empty()) {
        if (copies > cap) {  // the model itself never grows with a game's numbers
          check(false, "the model was asked for more copies than the command cap");
          return {};
        }
        offsets.clear();
        const float sx = source->x * -static_cast<float>(source->times / 2);
        const float sy = source->y * -static_cast<float>(source->times / 2);
        for (int ry = 0; ry <= (source->y != 0 ? source->times : 0); ++ry) {
          for (int rx = 0; rx <= (source->x != 0 ? source->times : 0); ++rx) {
            offsets.push_back({sx + rx * source->x, sy + ry * source->y});
          }
        }
      }
    }
    std::vector<RepeatDrawn> out;
    const RepeatXf final_item = final_of(n);
    const RepeatXf basis = source != nullptr ? final_of(*source) : kXfIdentity;
    bool sticky = false;  // the engine drops the clip after a copy that ends ignoring
    for (const auto &offset : offsets) {
      RepeatXf at = final_item;
      at[4] += basis[0] * offset[0] + basis[2] * offset[1];
      at[5] += basis[1] * offset[0] + basis[3] * offset[1];
      RepeatXf current = kXfIdentity;
      bool local = false;
      for (const RepeatCmd &c : n.cmds) {
        if (c.kind == RepeatCmd::Draw) {
          out.push_back({c.tag, xf_mul(at, current), sticky || local});
        } else if (c.kind == RepeatCmd::SetTransform) {
          current = c.xform;
        } else {
          local = c.flag;
        }
      }
      sticky = sticky || local;
    }
    return out;
  }
  std::vector<RepeatDrawn> played(const Node &n, const grc::rs2::ItemState &state) const {
    std::vector<RepeatDrawn> out;
    const RepeatXf final_item = final_of(n);
    RepeatXf current = kXfIdentity;
    bool ignore = false;
    for (const auto &c : state.commands) {
      if (c.kind == CommandKind::AddRect) {
        out.push_back({c.rect[2], xf_mul(final_item, current), ignore});
      } else if (c.kind == CommandKind::AddSetTransform) {
        current = c.transform;
      } else if (c.kind == CommandKind::AddClipIgnore) {
        ignore = c.clip_ignore;
      }
    }
    return out;
  }
  const grc::rs2::ItemState &published(uint64_t rid) const { return *item(last, nodes.at(rid).id); }
  std::size_t repeat_entries(const std::string &op) const {
    std::size_t count = 0;
    for (const auto &u : last.unsupported) {
      count += u.reason == UnsupportedReason::CanvasRepeat && u.op == op ? 1 : 0;
    }
    return count;
  }
  const Snapshot &verify(const std::string &what) {
    ++seq;
    last = m.snapshot(seq, frame).state;
    ++frame;
    bool any_set = false, any_mirror = false;
    for (const auto &[rid, node] : nodes) {
      const auto *state = item(last, node.id);
      if (state == nullptr) {
        check(false, what + ": item " + std::to_string(node.id) + " is published");
        continue;
      }
      bool refused = false, mirrored = false;
      const auto want = expected(node, &refused, &mirrored);
      (mirrored ? any_mirror : any_set) |= refused;
      const auto got = played(node, *state);
      bool same = want.size() == got.size();
      for (std::size_t i = 0; same && i < want.size(); ++i) {
        same = want[i].tag == got[i].tag && want[i].unclipped == got[i].unclipped;
        for (int k = 0; k < 6; ++k) {
          same = same && std::fabs(want[i].at[k] - got[i].at[k]) <=
                             1e-3f * std::max(1.0f, std::fabs(want[i].at[k]));
        }
      }
      check(same, what + ": item " + std::to_string(node.id) + " draws as the engine does (" +
                      std::to_string(got.size()) + " draws, the model " +
                      std::to_string(want.size()) + ")");
      check(state->commands.size() <= std::max<std::size_t>(cap, node.cmds.size()),
            what + ": the published list keeps the command cap");
    }
    check(repeat_entries("canvas_set_item_repeat") == (any_set ? 1u : 0u),
          what + ": canvas-repeat for set_repeat is present exactly while something is refused");
    check(repeat_entries("canvas_set_item_mirroring") == (any_mirror ? 1u : 0u),
          what + ": canvas-repeat for mirroring is present exactly while something is refused");
    check(m.stats().hc_shadow_mismatches == 0, what + ": patch equals full (" + m.hc_shadow_failure() + ")");
    return last;
  }
};

std::size_t count_kind(const grc::rs2::ItemState &state, CommandKind kind) {
  std::size_t n = 0;
  for (const auto &c : state.commands) n += c.kind == kind ? 1 : 0;
  return n;
}

const RepeatXf kTurned = {0.8f, 0.6f, -0.6f, 0.8f, 7, -3};
const RepeatXf kScaled = {2.0f, 0, 0, -0.5f, 4, 9};

void test_repeat_axes_and_times() {
  for (const auto &size : std::vector<std::array<float, 2>>{{100, 0}, {0, 80}, {100, 80}}) {
    for (int times = 1; times <= 3; ++times) {
      RepeatModel r;
      r.create(100);
      r.xform(100, kScaled);
      r.create(101, 100);
      r.xform(101, kTurned);
      r.record(100, {rc_draw(10)});
      r.record(101, {rc_draw(11), rc_draw(12)});
      r.repeat(100, size[0], size[1], times);
      r.verify("axes");
      const std::size_t copies = (size[0] != 0 ? times + 1 : 1) * (size[1] != 0 ? times + 1 : 1);
      const auto &source = r.published(100);
      check(source.commands.size() == 2 * copies, "one move and one rect for each copy");
      check(source.commands.size() >= 1 && source.commands[0].kind == CommandKind::AddSetTransform &&
                source.commands[0].transform ==
                    xf_move(size[0] * -static_cast<float>(times / 2),
                            size[1] * -static_cast<float>(times / 2)),
            "the first copy's move is the engine's start, in the source's own space");
      check(r.published(101).commands.size() == 3 * copies, "the child inherits the repeat");
    }
  }
}

void test_repeat_mirroring_and_nesting() {
  RepeatModel r;
  r.create(100);
  r.create(101, 100);
  r.create(102, 101);
  for (uint64_t rid : {100, 101, 102}) r.record(rid, {rc_draw(float(rid))});
  r.mirroring(101, 50, 0);  // not a child of the canvas: the engine refuses the call
  r.verify("mirroring below the canvas");
  check(r.published(101).commands.size() == 1, "mirroring needs a direct child of the canvas");
  r.m.canvas_set_item_mirroring(0x999, 100, 50, 0, r.frame);
  r.verify("mirroring on another canvas");
  check(r.published(100).commands.size() == 1, "mirroring needs the item's own canvas");
  r.mirroring(100, 50, 40);
  r.verify("mirrored");
  check(r.published(102).commands.size() == 8, "mirroring draws two copies each way");
  r.xform(101, kTurned);
  r.repeat(101, 30, 0, 2);
  r.verify("nested sources");
  check(r.published(101).commands.size() == 6 && r.published(102).commands.size() == 6 &&
            r.published(100).commands.size() == 8,
        "an own repeat replaces the inherited one, for its subtree");
  r.repeat(101, 0, 0, 2);
  r.verify("inner repeat ended");
  check(r.published(101).commands.size() == 8, "the nearest ancestor's repeat again");
  r.mirroring(100, 0, 0);
  r.verify("outer ended");
  check(r.published(102).commands.size() == 1 && r.published(100).commands.size() == 1,
        "no repeat left: the recorded lists");
}

void test_repeat_child_lifecycle() {
  RepeatModel r;
  r.create(100);
  r.repeat(100, 64, 0, 2);
  r.create(101);
  r.record(101, {rc_draw(5)});
  r.verify("outside");
  const uint64_t outside = r.published(101).content_version;
  r.set_parent(101, 100);
  r.verify("added");
  check(r.published(101).commands.size() == 6, "a child added under a repeating item is widened");
  const uint64_t added = r.published(101).content_version;
  const uint64_t digests = r.m.stats().cv_digests;
  const auto held = r.published(101).commands;
  r.xform(101, xf_move(17, 23));
  r.xform(100, kTurned);
  r.verify("moved");
  r.xform(100, kScaled);
  r.verify("source scaled");
  check(r.published(101).content_version == added && r.published(101).commands.shares(held) &&
            r.m.stats().cv_digests == digests,
        "moving, or turning and scaling the source, widens nothing again");
  r.xform(101, kTurned);
  r.verify("turned");
  check(r.published(101).content_version != added, "a turned child gets new moves");
  r.create(102, 101);
  r.record(102, {rc_draw(6)});
  r.verify("grandchild");
  r.xform(101, kScaled);
  r.verify("parent of a grandchild scaled");
  r.set_parent(101, kOnCanvas);
  r.verify("moved out");
  check(r.published(101).content_version == outside && r.published(101).commands.size() == 1 &&
            r.published(102).commands.size() == 1,
        "outside a repeat the recorded list is published, as before");
  r.set_parent(101, 100);
  r.verify("moved back");
  check(r.published(102).commands.size() == 6, "moved back in");
  r.free(101);
  r.verify("parent freed");
  check(r.published(102).commands.size() == 1, "an orphan is not repeated");
}

void test_repeat_on_off() {
  RepeatModel r;
  r.create(100);
  r.record(100, {rc_draw(3)});
  r.verify("plain");
  const uint64_t plain = r.published(100).content_version;
  r.repeat(100, 64, 0, 0);
  r.verify("times zero");
  r.repeat(100, 64, 0, 2);
  r.verify("on");
  r.repeat(100, 64, 0, -1);  // the engine ignores the call
  r.verify("negative times");
  check(r.published(100).commands.size() == 6, "negative times change nothing");
  r.record(100, {rc_draw(4), rc_draw(5)});
  r.verify("re-recorded");
  const uint64_t widened = r.published(100).content_version;
  const auto held = r.published(100).commands;
  const uint64_t digests = r.m.stats().cv_digests;
  r.record(100, {rc_draw(4), rc_draw(5)});
  r.verify("equal re-record");
  check(r.published(100).content_version == widened && r.published(100).commands.shares(held) &&
            r.m.stats().cv_digests == digests,
        "an equal re-record publishes the same list");
  r.repeat(100, 0, 0, 2);
  r.record(100, {rc_draw(3)});
  r.verify("off");
  check(r.published(100).commands.size() == 1 && r.published(100).content_version == plain,
        "off: the recorded list again");
}

void test_repeat_own_state() {
  const std::vector<std::vector<RepeatCmd>> lists = {
      {rc_xform(kTurned), rc_draw(1), rc_clip(false), rc_draw(2), rc_clip(true), rc_draw(3)},
      {rc_clip(true), rc_draw(1), rc_clip(false), rc_draw(2), rc_xform(kScaled)},
      {rc_clip(false), rc_draw(1), rc_clip(true)},
      {rc_draw(1), rc_xform(kScaled), rc_draw(2)},
  };
  const std::array<std::size_t, 4> clips = {2, 6, 2, 0};  // add_clip_ignore in three copies
  for (std::size_t i = 0; i < lists.size(); ++i) {
    RepeatModel r;
    r.create(100);
    r.repeat(100, 64, 0, 2);
    r.create(101, 100);
    r.xform(101, kTurned);
    r.record(101, lists[i]);
    r.verify("own transforms and clip_ignore " + std::to_string(i));
    check(count_kind(r.published(101), CommandKind::AddClipIgnore) == clips[i],
          "a list that ends ignoring keeps add_clip_ignore in its first copy only");
  }
}

void test_repeat_custom_rect() {
  RepeatModel r;
  r.create(100);
  r.create(101, 100);
  r.create(102, 100);  // no commands: the rectangle covers the copies all the same
  r.xform(101, {0, 1, -1, 0, 0, 0});
  r.record(100, {rc_draw(1)});
  r.record(101, {rc_draw(2)});
  for (uint64_t rid : {100, 101, 102}) r.m.set_custom_rect(rid, true, {10, 20, 30, 40}, r.frame);
  r.repeat(100, 100, 50, 2);
  r.verify("custom rect");
  check(r.published(100).custom_rect_rect == Rect4{-90, -30, 230, 140},
        "the source's rectangle covers every copy");
  // A quarter turn: the source's (x, y) offsets are (y, -x) in the child's space.
  check(r.published(101).custom_rect_rect == Rect4{-40, -80, 130, 240},
        "a turned child's rectangle covers every copy in its own space");
  check(r.published(102).custom_rect_rect == r.published(100).custom_rect_rect,
        "an item without commands too");
  r.repeat(100, 0, 0, 0);
  r.verify("custom rect off");
  check(r.published(101).custom_rect_rect == Rect4{10, 20, 30, 40}, "the set rectangle again");
}

void test_repeat_limits() {
  {
    RepeatModel r(8);
    r.create(100);
    r.record(100, {rc_draw(1), rc_draw(2), rc_draw(3)});
    r.repeat(100, 64, 0, 3);
    r.verify("too long");
    check(r.published(100).commands.size() == 3 && r.repeat_entries("canvas_set_item_repeat") == 1,
          "past the command cap the item is published once, and recorded");
    r.repeat(100, 64, 0, 1);
    r.verify("fits");
    check(r.published(100).commands.size() == 8 && r.repeat_entries("canvas_set_item_repeat") == 0,
          "at the cap it is widened and the entry leaves");
    r.repeat(100, 64, 64, 0x7fffffff);
    r.verify("huge times");
    r.free(100);
    r.verify("freed");
    check(r.last.unsupported.empty(), "a freed item takes its entry with it");
  }
  // 0: a canvas group on the item, 1: above the source, 2: between; 3: a back-buffer copy;
  // 4: the identity transform on the item.
  for (int which = 0; which < 5; ++which) {
    for (bool mirrored : {false, true}) {
      RepeatModel r;
      r.create(90);
      r.create(100, mirrored ? kOnCanvas : 90);
      if (mirrored && which == 1) continue;  // a mirrored source has no ancestor
      r.create(101, 100);
      r.create(102, 101);
      r.record(102, {rc_draw(1)});
      if (mirrored) {
        r.mirroring(100, 64, 0);
      } else {
        r.repeat(100, 64, 0, 2);
      }
      r.verify("before the limit");
      const std::size_t widened = r.published(102).commands.size();
      const std::string op = mirrored ? "canvas_set_item_mirroring" : "canvas_set_item_repeat";
      const auto apply = [&r, which](bool on) {
        if (which < 3) r.group(which == 0 ? 102 : which == 1 ? 90 : 101, on);
        if (which == 3) r.backbuffer(102, on);
        if (which == 4) r.identity(102, on);
      };
      apply(true);
      r.verify("limit " + std::to_string(which));
      check(widened > 1 && r.published(102).commands.size() == 1 && r.repeat_entries(op) == 1,
            "limit " + std::to_string(which) + " publishes once and records " + op);
      apply(false);
      r.verify("limit off " + std::to_string(which));
      check(r.published(102).commands.size() == widened && r.repeat_entries(op) == 0,
            "limit " + std::to_string(which) + " off: widened again, no entry");
    }
  }
  // The identity transform on an item between, and on the source.
  for (bool mirrored : {false, true}) {
    RepeatModel between;
    between.create(100);
    between.create(101, 100);
    between.xform(101, kTurned);
    between.create(102, 101);
    between.record(102, {rc_draw(1)});
    if (mirrored) {
      between.mirroring(100, 64, 0);
    } else {
      between.repeat(100, 64, 0, 2);
    }
    between.verify("identity: before");
    const std::size_t widened = between.published(102).commands.size();
    const std::string op = mirrored ? "canvas_set_item_mirroring" : "canvas_set_item_repeat";
    between.identity(101, true);
    between.verify("identity between");
    check(widened > 1 && between.published(102).commands.size() == widened &&
              between.repeat_entries(op) == 0,
          "identity between: the child is still widened, no entry");
    between.identity(100, true);
    between.verify("identity on the source");
    check(between.published(102).commands.size() == 1 && between.repeat_entries(op) == 1,
          "identity on the source: its child is published once and recorded " + op);
    between.identity(100, false);
    between.verify("identity off the source");
    check(between.published(102).commands.size() == widened && between.repeat_entries(op) == 0,
          "identity off the source: widened again");
  }
  RepeatModel r;
  r.create(100);
  r.repeat(100, 64, 0, 2);
  r.create(101, 100);
  r.record(101, {rc_draw(1)});
  r.xform(101, {1, 0, 0, 0, 0, 0});
  r.verify("singular");
  check(r.published(101).commands.size() == 1 && r.last.unsupported.empty(),
        "a singular basis publishes the recorded list alone, without an entry");
}

// The cap is checked before anything is allocated, whatever the numbers are.
void test_repeat_cap_before_allocation() {
  namespace rp = grc::rs::repeat;
  const std::vector<grc::rs2::Command> one(1);
  const float inf = std::numeric_limits<float>::infinity();
  const float nan = std::numeric_limits<float>::quiet_NaN();
  for (const float size : {64.0f, inf, nan}) {
    for (const int times : {1024, 0x7fffffff}) {
      rp::Plan plan;
      plan.own = {size, size, times};
      std::vector<grc::rs2::Command> out;
      check(rp::widen(one, plan, 1024, &out) == rp::Widened::Refused && out.capacity() == 0,
            "a widening past the cap allocates nothing (times " + std::to_string(times) + ")");
    }
  }
}

// The inline data of a widened list is limited to 1 MiB: the command cap alone lets a few large
// polygons grow past the message limit.
void test_repeat_data_limit() {
  namespace rp = grc::rs::repeat;
  constexpr std::size_t kHalf = (1u << 20) / 2;  // two copies reach the limit
  const auto polygon = [](std::size_t n) {
    grc::rs2::Command c;
    c.kind = CommandKind::AddPrimitive;
    c.points.resize(n);
    c.colors.resize(n);
    c.uvs.resize(n);
    return c;
  };
  rp::Plan twice;
  twice.own = {64.0f, 0.0f, 1};
  // 32 bytes a point, in two commands, so that the sum over the list is what counts.
  std::vector<grc::rs2::Command> in = {polygon(kHalf / 64), polygon(kHalf / 64)};
  std::vector<grc::rs2::Command> out;
  check(rp::widen(in, twice, 1024, &out) == rp::Widened::Widened && out.size() == 6,
        "a list at the data limit is widened");
  in[1].indices.resize(1);
  std::vector<grc::rs2::Command>().swap(out);
  check(rp::widen(in, twice, 1024, &out) == rp::Widened::Refused && out.capacity() == 0,
        "four bytes past the data limit allocate nothing");
  rp::Plan many;
  many.own = {64.0f, 0.0f, 511};
  std::vector<grc::rs2::Command>().swap(out);
  check(rp::widen({polygon(1024)}, many, 1024, &out) == rp::Widened::Refused && out.capacity() == 0,
        "512 copies of a 32 KiB polygon are refused, though the commands fit");

  // Through the mirror: at the limit, a step past it, and a list above the limit by itself.
  for (const std::size_t points : {std::size_t{kHalf / 32}, std::size_t{kHalf / 32 + 1}, std::size_t{(1u << 20) / 32 + 1}}) {
    Mirror m;
    bind_root(&m);
    m.set_hc_shadow(true);
    m.canvas_item_create(100, 1);
    m.set_parent(100, kRootCanvas, 1);
    m.add_primitive(100, std::vector<grc::rs2::Point2>(points), std::vector<grc::rs2::Color4>(points),
                    std::vector<grc::rs2::Point2>(points), 0, true, 1);
    m.canvas_set_item_repeat(100, 64, 0, 1, 1);
    const Snapshot snapshot = m.snapshot(1, 1).state;
    std::size_t entries = 0;
    for (const auto &u : snapshot.unsupported) {
      entries += u.reason == UnsupportedReason::CanvasRepeat ? 1 : 0;
    }
    const bool fits = points == kHalf / 32;
    const auto *state = item(snapshot, 1);
    check(state != nullptr && state->commands.size() == (fits ? 4u : 1u) &&
              entries == (fits ? 0u : 1u) && m.stats().hc_shadow_mismatches == 0,
          "data limit: " + std::to_string(points) + " points " +
              (fits ? "are widened" : "are published once, with canvas-repeat"));
  }
}

void test_repeat_particles_and_multimesh() {
  Mirror m;
  pt_scene(&m);  // item 100 draws emitter 1
  m.set_hc_shadow(true);
  m.set_parent(100, kRootCanvas, 1);
  m.multimesh_create(0x700, 1);
  m.multimesh_allocate_data(0x700, 2, 0, true, true, false, 1);
  m.add_multimesh(100, 0x700, 0, 1);
  m.canvas_set_item_repeat(100, 64, 0, 2, 1);
  const Snapshot s = m.snapshot(1, 1).state;
  const auto *state = item(s, 1);
  check(state != nullptr && count_kind(*state, CommandKind::AddParticles) == 3 &&
            count_kind(*state, CommandKind::AddMultimesh) == 3 &&
            count_kind(*state, CommandKind::AddSetTransform) == 3,
        "every copy draws the emitter and the multimesh");
  check(s.particles.size() == 1 && s.multimeshes.size() == 1, "one entry each, named three times");
  m.canvas_set_item_repeat(100, 0, 0, 0, 2);
  const Snapshot off = m.snapshot(2, 2).state;
  check(item(off, 1) != nullptr && item(off, 1)->commands.size() == 2, "off: recorded again");
  check(m.stats().hc_shadow_mismatches == 0, "particles: patch equals full (" + m.hc_shadow_failure() + ")");
}

void test_repeat_flipbook() {
  Mirror m;
  bind_root(&m);
  m.canvas_item_create(100, 1);
  m.set_parent(100, kRootCanvas, 1);
  m.texture_2d_placeholder_create(200, 1);
  m.add_texture_rect(100, kRect, 200, false, kRed, false, 1);
  grc::rs::flipbooks::Target once;
  check(m.flipbook_target(100, &once) && once.content.has_value(), "one textured rect pairs");
  m.canvas_set_item_repeat(100, 64, 0, 2, 1);
  grc::rs::flipbooks::Target copies;
  check(m.flipbook_target(100, &copies) && !copies.content.has_value(),
        "three copies of it are several textured rects: no pairing by index");
}

void test_repeat_random() {
  std::mt19937 rng(20261231);
  const auto pick = [&rng](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
  const std::vector<RepeatXf> xforms = {kXfIdentity, kTurned, kScaled, xf_move(13, -8),
                                        {0, 1, -1, 0, 5, 5}, {1, 0, 0.5f, 1, 2, 2},
                                        {0, 0, 0, 1, 3, 3}};
  const int failures = g_failures;
  for (int sequence = 0; sequence < 200 && g_failures == failures; ++sequence) {
    RepeatModel r(24);
    std::vector<uint64_t> live;
    uint64_t next_rid = 100;
    for (int step = 0; step < 24; ++step) {
      const int op = live.size() < 2 ? 0 : pick(12);
      const uint64_t rid = live.empty() ? 0 : live[pick(static_cast<int>(live.size()))];
      const auto other = [&]() -> uint64_t {
        const int k = pick(static_cast<int>(live.size()) + 2);
        return k >= static_cast<int>(live.size()) ? (k == static_cast<int>(live.size()) ? kOnCanvas : kNowhere)
                                                  : live[k];
      };
      if (op == 0 && live.size() < 6) {
        const uint64_t fresh = next_rid++;
        r.create(fresh, live.empty() || pick(3) == 0 ? kOnCanvas : rid);
        r.record(fresh, {rc_draw(float(fresh))});
        live.push_back(fresh);
      } else if (op == 1) {
        r.xform(rid, xforms[pick(static_cast<int>(xforms.size()))]);
      } else if (op == 2) {
        const uint64_t parent = other();
        bool cycle = false;
        for (uint64_t at = parent; at != kOnCanvas && at != kNowhere; at = r.nodes[at].parent) {
          cycle = cycle || at == rid;
        }
        if (!cycle) r.set_parent(rid, parent);
      } else if (op == 3 || op == 4) {
        r.repeat(rid, pick(3) * 40.0f, pick(3) == 0 ? 30.0f : 0.0f, pick(5) - 1);
      } else if (op == 5) {
        r.mirroring(rid, pick(2) * 70.0f, 0);
      } else if (op == 6) {
        std::vector<RepeatCmd> cmds;
        for (int i = pick(5); i > 0; --i) {
          const int kind = pick(4);
          cmds.push_back(kind == 0 ? rc_xform(xforms[pick(static_cast<int>(xforms.size()))])
                         : kind == 1 ? rc_clip(pick(2) == 0)
                                     : rc_draw(float(1 + pick(50))));
        }
        r.record(rid, cmds);
      } else if (op == 7) {
        r.group(rid, pick(4) == 0);
      } else if (op == 8) {
        r.backbuffer(rid, pick(3) == 0);
      } else if (op == 9) {
        r.identity(rid, pick(4) == 0);
      } else if (op == 10) {
        r.free(rid);
        live.erase(std::find(live.begin(), live.end(), rid));
      }
      if (step % 3 == 2 || pick(3) == 0) {
        r.verify("random " + std::to_string(sequence) + " step " + std::to_string(step));
      }
    }
    r.verify("random " + std::to_string(sequence) + " end");
  }
}

// Godot 4.1.1 mirrors by drawing the whole subtree again, moved in canvas space, and keeps the
// vector on the canvas's child entry. Lists per item cannot say that: published once and recorded.
void test_repeat_411_mirroring() {
  const std::string op = "canvas_set_item_mirroring";
  for (const bool old : {true, false}) {
    grc::select_engine_profile(old ? grc::kGodot411 : grc::kGodot451);
    const std::string on = old ? "4.1.1: " : "4.5.1: ";
    RepeatModel r;
    r.create(100);
    r.xform(100, kScaled);
    r.create(101, 100);
    r.record(100, {rc_draw(10)});
    r.record(101, {rc_draw(11)});
    r.m.set_custom_rect(101, true, {10, 20, 30, 40}, r.frame);
    // The model is the 4.5.1 engine's, so these cases check the lists themselves.
    const auto publish = [&r, &on]() {
      r.last = r.m.snapshot(++r.seq, r.frame).state;
      ++r.frame;
      check(r.m.stats().hc_shadow_mismatches == 0,
            on + "patch equals full (" + r.m.hc_shadow_failure() + ")");
    };
    const auto once = [&r, &on, &publish, &op](const std::string &what, std::size_t entries) {
      publish();
      check(r.published(100).commands.size() == 1 && r.published(101).commands.size() == 1,
            on + what + ": the recorded lists, once");
      check(r.repeat_entries(op) == entries, on + what + ": " + std::to_string(entries) +
                                                 " canvas-repeat entries");
      check(r.published(101).custom_rect_rect == Rect4{10, 20, 30, 40},
            on + what + ": the custom rectangle is the set one");
    };
    const auto mirrored = [&](const std::string &what) {
      r.m.canvas_set_item_mirroring(kRootCanvas, 100, 100, 0, r.frame);
      if (old) {
        once(what, 1);
        check(!r.m.repeated_below_source(101), on + what + ": nothing is copied below the source");
      } else {
        publish();
        check(r.published(100).commands.size() == 4 && r.published(101).commands.size() == 4 &&
                  r.repeat_entries(op) == 0 && r.m.repeated_below_source(101),
              on + what + ": widened");
      }
    };
    mirrored("mirrored");
    r.m.canvas_set_item_mirroring(kRootCanvas, 100, 0, 0, r.frame);
    once("mirroring ended", 0);
    mirrored("mirrored again");
    // The engine discards the child entry and makes a new one, the same canvas included.
    r.set_parent(100, kOnCanvas);
    if (old) {
      once("reparented", 0);
    } else {
      publish();
      check(r.published(101).commands.size() == 4, on + "reparented: the item keeps its mirroring");
    }
    mirrored("mirrored after reparenting");
    r.create(200, kNowhere);
    r.set_parent(100, 200);
    r.set_parent(100, kOnCanvas);
    if (old) once("moved away and back", 0);
    r.m.canvas_create(300, r.frame);
    r.m.set_parent(100, 300, r.frame);
    r.m.canvas_set_item_mirroring(300, 100, 100, 0, r.frame);
    r.m.free_rid(300, r.frame);
    r.set_parent(101, kNowhere);
    r.set_parent(101, 100);
    publish();
    check(r.published(101).commands.size() == (old ? 1u : 4u) && r.repeat_entries(op) == 0,
          on + "canvas freed: no entry is left");
  }
  grc::select_engine_profile(grc::kGodot451);
}

// A recording of widened lists for rs-core-check (--write-repeat <prefix>).
void test_repeat_recording(const char *prefix) {
  Mirror m;
  pt_scene(&m);
  m.set_hc_shadow(true);
  m.set_parent(100, kRootCanvas, 1);
  m.canvas_item_create(101, 1);
  m.set_parent(101, 100, 1);
  m.set_transform(101, kTurned, 1);
  m.add_set_transform(101, kScaled, 1);
  m.add_clip_ignore(101, false, 1);
  m.add_rect(101, kRect, kRed, false, 1);
  m.add_clip_ignore(101, true, 1);
  m.add_rect(101, kRect, kGreen, false, 1);
  m.set_custom_rect(101, true, {0, 0, 16, 16}, 1);
  std::vector<Snapshot> states;
  states.push_back(m.snapshot(1, 1).state);
  m.canvas_set_item_repeat(100, 64, 32, 2, 2);
  states.push_back(m.snapshot(2, 2).state);
  m.set_transform(100, xf_move(9, 9), 3);
  states.push_back(m.snapshot(3, 3).state);
  m.set_canvas_group_mode(101, 1, 10, false, 0, false, 4);
  states.push_back(m.snapshot(4, 4).state);
  m.set_canvas_group_mode(101, 0, 10, false, 0, false, 5);
  m.canvas_set_item_repeat(100, 0, 0, 0, 5);
  states.push_back(m.snapshot(5, 5).state);
  check(m.stats().hc_shadow_mismatches == 0, "recording: patch equals full (" + m.hc_shadow_failure() + ")");
  if (prefix != nullptr) {
    write_test_wire(prefix, states, true);
  }
}

int main(int argc, char **argv) {
  // HC4a: RS_MIRROR_TEST_SHADOW=1 (the rs_mirror_shadow ctest) runs every case with the shadow
  // oracle on: every snapshot of every Mirror is also built by the full walk and compared.
  const char *shadow = std::getenv("RS_MIRROR_TEST_SHADOW");
  const bool shadow_on = shadow != nullptr && std::string(shadow) == "1";
  Mirror::set_default_hc_shadow(shadow_on);
  test_v15_size_override_and_hint_watch();
  test_hc4a_persistent_tables();
  test_hc4a_shadow_sabotages();
  test_hc4b_resource_tables();
  test_hc4b_skip_dirty_texture();
  test_same_value_set_material_keeps_epoch();
  test_particles_defaults_and_versions();
  test_recover_index_notes();
  test_recover_command_builders();
  test_recover_index_bounds();
  test_pending_command_recovery();
  test_pending_particles_recovery();
  test_pending_proxy_recovery();
  test_pending_canvas_diffuse_recovery();
  test_recover_adoption();
  test_recover_replace();
  test_recover_replace_noops_and_stale();
  test_recover_image_only_targets();
  test_particles_trail_poses_need_trails();
  test_particles_adopt();
  test_particles_reasons_and_publication();
  test_particles_emits_and_drop_restart();
  test_particles_builtin_and_array();
  test_particles_program(argc == 3 && std::string(argv[1]) == "--write-program" ? argv[2] : nullptr);
  test_ppm_unknown_candidates();
  test_ppm_resolve_candidates();
  test_ppm_queue();
  test_multimesh_shadow_and_versions();
  test_multimesh_reasons();
  test_multimesh_publication_and_free();
  test_multimesh_stale_buffer_and_patch();
  test_v11_mesh_classification();
  test_v11_mesh_modes();
  test_v11_stable_content_version();
  test_hc2_shared_command_lists();
  test_mesh_serving_owners();
  test_hc3_lazy_mesh_surfaces();
  test_keyed_surfaces_leave_no_names();
  test_animated_mesh_changes_no_map();
  test_backbuffer_state();
  test_fresh_session();
  test_canvas2d_root_view();
  test_canvas2d_maps();
  test_published_globals();
  test_shader_globals();
  test_flipbook_canvas_map_remap();
  test_ids_and_recycled_rid();
  test_append_on_same_parent();
  test_flipbook_idle_redraw();
  test_flipbook_source_lifetime();
  test_flipbook_replacement_cancels_previous_id();
  test_flipbook_atlas_regions();
  test_flipbook_supplemental_update();
  test_free_canvas_and_item();
  test_content_versions();
  test_setters();
  test_unsupported_and_material();
  test_unknown_material_with_parent_material();
  test_viewport_hooks();
  test_unknown_rid();
  test_root_query_failure();
  test_omit_update();
  test_capacity();
  test_process_wide_gate();
  test_release_hot_bits_follow_mirror();
  test_detach_reattach_keeps_id();
  test_raw_parent_free_leaves_detached_child();
  test_rs_defaults();
  test_set_z_relative_and_behind();
  test_tie_two_siblings();
  test_tie_non_drawing_never_ties();
  test_tie_children_only_counts_as_drawing();
  test_tie_three_way();
  test_tie_under_item_children();
  test_tie_resolved_by_set_draw_index();
  test_tie_ordering_with_unsupported_op();
  test_tie_new_top_level_item_until_raise();
  test_degenerate_host_size_first();
  test_root_size_enforce_failed();
  test_omit_op_free();
  test_omit_op_visible_only();
  test_omit_op_identity_creates();
  test_epoch();
  test_process_wide_g1b2();
  test_texture_ids_versions_and_payloads();
  test_texture_replace_free_and_tombstones();
  test_texture_unsupported_copies_and_filters();
  test_texture_omit_op_and_spurious();
  test_canvas_texture();
  test_freed_canvas_texture_diffuse();
  test_canvas_texture_headless_refusal();
  test_clear_resets_clip();
  test_clear_then_reassert_clip();
  test_omit_clip_then_clear();
  test_clip_ignore_tap();
  test_geometry_taps();
  test_geometry_texture_ambiguity();
  test_perturb_vertex();
  test_msdf_command_with_outline();
  test_msdf_unknown_texture();
  test_msdf_omit_op();
  test_perturb_glyph();
  test_attach_skeleton_tap();
  test_mesh_table_lifecycle();
  test_mesh_add_mesh_and_tombstones();
  test_mesh_unsupported_and_unknown();
  test_mesh_omit_op_and_perturb_vertex();
  test_skip_returns(argc == 3 && std::string(argv[1]) == "--write-skip" ? argv[2] : nullptr);
  test_skip_random();
  test_skip_strict_default_unchanged();
  test_skip_unknown_target();
  test_skip_unknown_parent();
  test_skip_reparent_into_and_out_of_withheld();
  test_skip_free_unknown();
  test_skip_patch_full_equivalence();
  test_material_tables_lifecycle();
  test_material_params();
  test_material_params_shared();
  test_material_unresolved_shader_defaults();
  test_material_unresolved_default();
  test_material_items_and_derived_entries();
  test_canvas_modulate_and_light();
  test_canvas_layers();
  test_canvas_session_entries();
  test_repeat_axes_and_times();
  test_repeat_mirroring_and_nesting();
  test_repeat_child_lifecycle();
  test_repeat_on_off();
  test_repeat_own_state();
  test_repeat_custom_rect();
  test_repeat_cap_before_allocation();
  test_repeat_limits();
  test_repeat_data_limit();
  test_repeat_particles_and_multimesh();
  test_repeat_flipbook();
  test_repeat_random();
  test_repeat_411_mirroring();
  test_repeat_recording(argc == 3 && std::string(argv[1]) == "--write-repeat" ? argv[2] : nullptr);
  test_static_textures();
  test_shader_policy_and_perturb();
  test_material_omit_op();
  test_reference_tombstones();
  test_reference_counts_stale_rerecord();
  test_reference_counts_randomized();
  if (shadow_on) {
    check(Mirror::hc_shadow_mismatches_total() == g_expected_shadow_mismatches,
          "HC4a shadow oracle: every snapshot of every case equals the full walk");
  }
  if (g_failures != 0) {
    std::fprintf(stderr, "rs_mirror_test: %d of %d checks failed\n", g_failures, g_checks);
    return 1;
  }
  std::printf("rs_mirror_test: all %d checks passed\n", g_checks);
  return 0;
}
