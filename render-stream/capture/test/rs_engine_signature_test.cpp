// The hooks whose signature the engine profile selects, armed over a fake server: the slot gets
// every argument the caller passed, at default and other values, and the values the wire does not
// carry are counted in counters.json.
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "abi.h"
#include "calib.h"
#include "engine_profile.h"
#include "entry_internal.h"
#include "fake_godot_iface.h"
#include "hooks.h"
#include "rs_registry.h"
#include "vtable.h"

namespace {
using namespace grc;

int failures = 0;
void check(bool ok, const std::string &what) {
  if (!ok) {
    ++failures;
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
  }
}

struct Call {
  std::uint64_t rid = 0;
  int width = 0, height = 0, views = 0;
  float time = 0, residual = 0;
  int count = 0;
} g_call;

// The fake server's methods, each with its engine's signature.
void size_451(void *, RID viewport, int width, int height) {
  g_call = {.rid = viewport.id, .width = width, .height = height, .count = g_call.count + 1};
}
void size_472(void *, RID viewport, int width, int height, int views) {
  g_call = {.rid = viewport.id, .width = width, .height = height, .views = views,
            .count = g_call.count + 1};
}
void time_451(void *, RID particles, float time) {
  g_call = {.rid = particles.id, .time = time, .count = g_call.count + 1};
}
void time_472(void *, RID particles, float time, float residual) {
  g_call = {.rid = particles.id, .time = time, .residual = residual, .count = g_call.count + 1};
}

struct Server {
  void **vptr = nullptr;
  void *table[4] = {};
  ShadowVtable shadow;

  bool arm(void *size, void *time) {
    table[2] = size;
    table[3] = time;
    vptr = table + 2;
    Calibration calib;
    calib.slots.emplace_back("viewport_set_size", 0);
    calib.slots.emplace_back("particles_request_process_time", 1);
    HookPlan plan;
    hooks_plan(calib, &plan);
    std::string error;
    return plan.replacements.size() == 2 && shadow.arm(this, 2, plan.replacements, &error);
  }
  template <typename Fn>
  Fn slot(int index) { return reinterpret_cast<Fn>(vptr[index]); }
};

bool counted(const std::string &name, int value) {
  return hooks_counters_json(0, 0).find("\"" + name + "\": " + std::to_string(value)) !=
         std::string::npos;
}

void unavailable_viewports() {
  check(!hooks_viewports_planned(), "4.1.1 viewport hooks unavailable");
  entry_impl::g_viewports.policy.on = true;
  check(std::string(rs2::to_wire(entry_impl::viewports_mode())) == "unavailable",
        "4.1.1 reports missing viewport hooks, not an opt-out");
}

void draw(void *, RID, RID, RID) {}

void unavailable_draw(const Calibration &calib, const HookPlan &plan, const char *op, bool planned) {
  check(!planned, std::string(op) + " family unavailable");
  rs::mirror_enable(true);
  auto &mirror = rs::mirror_instance();
  mirror.set_root(1, 2, rs2::kIdentityXform);
  mirror.canvas_item_create(100, 1);
  for (const auto &replacement : plan.replacements) {
    if (replacement.index != static_cast<std::size_t>(calib.slot(op))) continue;
    *replacement.original_out = reinterpret_cast<void *>(&draw);
    reinterpret_cast<decltype(&draw)>(replacement.hook)(nullptr, RID{100}, RID{200}, RID{});
  }
  const auto state = mirror.snapshot(1, 1).state;
  check(state.unsupported.size() == 1 && state.unsupported.front().op == op &&
            state.unsupported.front().reason == rs2::UnsupportedReason::UnsupportedOp,
        std::string(op) + " reports unsupported-op");
  rs::mirror_enable(false);
  rs::mirror_release();
}

#if defined(__linux__) && defined(__x86_64__)
// SysV passes the missing fifth integer argument in r8 (floats use SSE) and the
// missing seventh on the stack. Enter the planned thunk with a true value there.
// self points at the target. The push also aligns the stack before the nested call.
extern "C" void call_rect(void *, RID, const Rect2 *, const Color *);
extern "C" void call_circle(void *, RID, const Point2 *, float, const Color *);
extern "C" void call_multiline(void *, RID, const Vector<Point2> *, const Vector<Color> *, float);
extern "C" void call_allocate(void *, RID, int, int32_t, bool, bool);
asm(".text\n"
    "call_rect:\ncall_circle:\ncall_multiline:\n"
    "mov $1, %r8d\n"
    "jmp *(%rdi)\n"
    "call_allocate:\n"
    "pushq $1\n"
    "call *(%rdi)\n"
    "add $8, %rsp\n"
    "ret\n");

void signatures_411(const Calibration &calib, const HookPlan &plan) {
  const auto target = [&](const char *name, auto fn, bool lean = false) -> void * {
    for (const auto &r : plan.replacements) {
      if (r.index != static_cast<size_t>(calib.slot(name))) continue;
      *r.original_out = reinterpret_cast<void *>(fn);
      return lean ? r.lean_hook : r.hook;
    }
    return nullptr;
  };
  static Rect2 rect{};
  static Color color{};
  static Vector<Point2> points{};
  static Vector<Color> colors{};
  static int calls;
#if SCENEWIRE_DEV_PATHS  // only developer builds record the arguments
  hooks_set_validation_log(true);
#endif
  void *r = target("canvas_item_add_rect", +[](void *, RID id, const Rect2 *p, const Color *c) {
    check(id.id == 11 && p == &rect && c == &color, "rect forwarded");
    ++calls;
  });
  void *c = target("canvas_item_add_circle",
                   +[](void *, RID id, const Point2 *p, float radius, const Color *tint) {
    check(id.id == 12 && p == &rect.position && radius == 3 && tint == &color, "circle forwarded");
    ++calls;
  });
  void *m = target("canvas_item_add_multiline",
                   +[](void *, RID id, const Vector<Point2> *p, const Vector<Color> *tint, float w) {
    check(id.id == 13 && p == &points && tint == &colors && w == 2, "multiline forwarded");
    ++calls;
  });
  if (r) call_rect(&r, RID{11}, &rect, &color);
  if (c) call_circle(&c, RID{12}, &rect.position, 3, &color);
  if (m) call_multiline(&m, RID{13}, &points, &colors, 2);
#if SCENEWIRE_DEV_PATHS
  const std::string json = hooks_counters_json(0, 0);
  const std::string field = "\"antialiased\": false";
  int recorded = 0;
  for (auto pos = json.find(field); pos != std::string::npos; pos = json.find(field, pos + 1))
    ++recorded;
  check(recorded == 3, "rect, circle and multiline record antialiased=false");
  hooks_set_validation_log(false);
#endif

  rs::registry_configure(true, rs::RegistryFault::None);
  for (bool lean : {false, true}) {
    const RID rid{lean ? 15u : 14u};
    rs::registry_note_create(rid.id, rs::RegistryKind::Multimesh);
    void *a = target("multimesh_allocate_data",
                     +[](void *, RID id, int n, int32_t fmt, bool use_colors, bool custom) {
      check((id.id == 14 || id.id == 15) && n == 5 && fmt == 1 && use_colors && !custom,
            "allocate forwarded");
      ++calls;
    }, lean);
    if (a) call_allocate(&a, rid, 5, 1, true, false);
    rs::RegistryMultimesh entry;
    check(rs::registry_multimesh(rid.id, &entry) && entry.allocated && entry.instances == 5 &&
              entry.format == 1 && entry.colors && !entry.custom && !entry.indirect,
          lean ? "lean allocation records indirect=false" : "allocation records indirect=false");
  }
  check(calls == 5, "one original call per 4.1.1 thunk");
  rs::registry_configure(false, rs::RegistryFault::None);
}
#endif

// detach() asks hooks_in_draw(): the draw's own hook holds an attachment reader until it returns,
// also while the callback after the draw runs.
struct Drawing {
  void (*hook)(void *, bool, double) = nullptr;
  int originals = 0, after = 0;
  bool nested = false;
} g_drawing;

void in_draw(const Calibration &calib, const HookPlan &plan) {
  for (const auto &r : plan.replacements) {
    if (r.index != static_cast<std::size_t>(calib.slot("draw"))) continue;
    *r.original_out = reinterpret_cast<void *>(+[](void *, bool, double) {
      ++g_drawing.originals;
      check(hooks_in_draw(), "in a draw while the engine draws");
      if (g_drawing.nested) return;
      g_drawing.nested = true;
      g_drawing.hook(nullptr, false, 0);
      check(hooks_in_draw() && g_drawing.after == 0, "a nested draw does not end the outer one");
    });
    g_drawing.hook = reinterpret_cast<decltype(g_drawing.hook)>(r.hook);
  }
  check(g_drawing.hook != nullptr, "4.1.1 plans the draw hook");
  if (!g_drawing.hook) return;
  hooks_set_after_draw([] {
    ++g_drawing.after;
    check(hooks_in_draw(), "in a draw while the callback after it runs");
  });
  g_drawing.hook(nullptr, false, 0);
  hooks_set_after_draw(nullptr);
  check(!hooks_in_draw(), "no draw after the outer hook returned");
  check(g_drawing.originals == 2 && g_drawing.after == 1, "one callback for the outermost draw");
}

// The callback after sync counts as a draw for detach(), and no sync inside a draw or inside the
// callback itself starts another.
struct Syncing {
  void (*hook)(void *) = nullptr;
  int originals = 0, after = 0;
} g_syncing;

void after_sync(const Calibration &calib, const HookPlan &plan) {
  for (const auto &r : plan.replacements) {
    if (r.index != static_cast<std::size_t>(calib.slot("sync"))) continue;
    *r.original_out = reinterpret_cast<void *>(+[](void *) { ++g_syncing.originals; });
    g_syncing.hook = reinterpret_cast<decltype(g_syncing.hook)>(r.hook);
    check(!r.standby, "sync is hooked only while armed");
  }
  check(g_syncing.hook != nullptr, "4.1.1 plans the sync hook");
  if (!g_syncing.hook) return;
  g_syncing.hook(nullptr);
  hooks_set_after_sync([] {
    ++g_syncing.after;
    check(hooks_in_draw() && g_syncing.originals == 2 * g_syncing.after, "called after the engine's sync");
    g_syncing.hook(nullptr);
    g_drawing.hook(nullptr, false, 0);
  });
  hooks_set_after_draw([] { check(false, "a draw inside the callback closes nothing"); });
  g_syncing.hook(nullptr);
  check(!hooks_in_draw(), "no draw after the sync returned");
  std::thread([] { g_syncing.hook(nullptr); }).join();
  check(g_syncing.after == 1 && g_syncing.originals == 4, "one callback, on the main thread only");
  hooks_set_after_draw([] { g_syncing.hook(nullptr); });
  g_drawing.hook(nullptr, false, 0);
  check(g_syncing.after == 1, "no callback for a sync inside a draw");
  hooks_set_after_draw(nullptr);
  hooks_set_after_sync(nullptr);
}

void run_411() {
  Calibration calib;
  std::string error;
  if (!load_calibration(std::string(GRC_CALIBRATION_DIR) + "/godot-4.1.1-stable-linux-release.json",
                        &calib, &error)) {
    check(false, error);
    return;
  }
  const auto *profile = engine_profile_for_version("Godot Engine v4.1.1.stable.official");
  check(profile != nullptr, "4.1.1 hook profile");
  if (!profile) return;
  select_engine_profile(*profile);
  hooks_set_viewports(true, false);
  HookPlan plan;
  check(hooks_plan(calib, &plan), "4.1.1 hooks plan");
#if defined(__linux__) && defined(__x86_64__)
  signatures_411(calib, plan);
#endif
  in_draw(calib, plan);
  after_sync(calib, plan);
  unavailable_viewports();
  unavailable_draw(calib, plan, "canvas_item_add_multimesh", hooks_multimesh_planned());
  unavailable_draw(calib, plan, "canvas_item_add_particles", hooks_particles_planned());
}

void run_451() {
  select_engine_profile(kGodot451);
  Server s;
  if (!s.arm(reinterpret_cast<void *>(&size_451), reinterpret_cast<void *>(&time_451))) {
    check(false, "4.5.1 table arms");
    return;
  }
  check(!hooks_method_counts().contains("sync"), "no sync hook where the engine has a frame callback");
  s.slot<decltype(&size_451)>(0)(&s, RID{7}, 640, 480);
  check(g_call.rid == 7 && g_call.width == 640 && g_call.height == 480, "4.5.1 viewport size");
  s.slot<decltype(&time_451)>(1)(&s, RID{8}, 1.5f);
  check(g_call.rid == 8 && g_call.time == 1.5f, "4.5.1 process time");
  const std::string json = hooks_counters_json(0, 0);
  check(json.find("view_count_other") == std::string::npos &&
            json.find("residual_nonzero") == std::string::npos,
        "4.5.1 counters are unchanged");
}

void run_472() {
  select_engine_profile(kGodot472);
  Server s;
  if (!s.arm(reinterpret_cast<void *>(&size_472), reinterpret_cast<void *>(&time_472))) {
    check(false, "4.7.2 table arms");
    return;
  }
  const auto size = s.slot<decltype(&size_472)>(0);
  const auto time = s.slot<decltype(&time_472)>(1);
  size(&s, RID{7}, 640, 480, 1);
  check(g_call.rid == 7 && g_call.width == 640 && g_call.height == 480 && g_call.views == 1,
        "4.7.2 default view count");
  time(&s, RID{8}, 1.5f, 0.0f);
  check(g_call.rid == 8 && g_call.time == 1.5f && g_call.residual == 0.0f,
        "4.7.2 default residual");
  check(counted("viewport_view_count_other", 0) && counted("particle_residual_nonzero", 0),
        "default values are not counted");
  for (const int views : {2, 0}) {
    size(&s, RID{9}, 320, 200, views);
    check(g_call.rid == 9 && g_call.width == 320 && g_call.height == 200 && g_call.views == views,
          "4.7.2 view count " + std::to_string(views));
  }
  time(&s, RID{10}, 2.5f, 0.25f);
  check(g_call.rid == 10 && g_call.time == 2.5f && g_call.residual == 0.25f, "4.7.2 residual");
  check(counted("viewport_view_count_other", 2), "other view counts are counted");
  check(counted("particle_residual_nonzero", 1), "a nonzero residual is counted");
  check(g_call.count == 7, "one engine call per call");
}

}  // namespace

int main() {
  fake::install();
  hooks_set_main_thread();
  hooks_attachment_open();
  run_451();
  run_472();
  run_411();
  std::printf("rs_engine_signature: %s\n", failures == 0 ? "ok" : "failed");
  return failures == 0 ? 0 : 1;
}
