// The hooks whose signature the engine profile selects, armed over a fake server: the slot gets
// every argument the caller passed, at default and other values, and the values the wire does not
// carry are counted in counters.json.
#include <cstdio>
#include <string>
#include <vector>

#include "abi.h"
#include "calib.h"
#include "engine_profile.h"
#include "fake_godot_iface.h"
#include "hooks.h"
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

void run_451() {
  select_engine_profile(kGodot451);
  Server s;
  if (!s.arm(reinterpret_cast<void *>(&size_451), reinterpret_cast<void *>(&time_451))) {
    check(false, "4.5.1 table arms");
    return;
  }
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
  std::printf("rs_engine_signature: %s\n", failures == 0 ? "ok" : "failed");
  return failures == 0 ? 0 : 1;
}
