#include "rs_resource_log.h"

#include <chrono>
#include <cstdio>
#include <future>
#include <mutex>
#include <utility>

static_assert(!SCENEWIRE_DEV_PATHS);

namespace grc::rs {
struct ResourceLogTestAccess {
  static std::mutex &mutex(ResourceLog &log) { return log.mutex_; }
  static void emit_proxy(ResourceLog &log, const TapContext &ctx) {
    log.emit_proxy(ctx, "adopt", 8, 7, ResourceLog::Entry{});
  }
};
}  // namespace grc::rs

int main() {
  using namespace grc::rs;
  using namespace std::chrono_literals;

  TapContext ctx{};
  ResourceLog log;
  log.start(ctx.t_ns, 1, false);

  int checks = 0;
  int failures = 0;
  const auto expect = [&](bool passed, const char *message) {
    ++checks;
    if (!passed) {
      ++failures;
      std::fprintf(stderr, "FAIL: %s\n", message);
    }
  };
  const auto returns_with_mutex_held = [&](const char *method, auto call) {
    std::unique_lock lock(ResourceLogTestAccess::mutex(log));
    auto done = std::async(std::launch::async, std::move(call));
    expect(done.wait_for(2s) == std::future_status::ready, method);
    // Release the mutex before joining so a regression reports failure and can exit.
    lock.unlock();
    done.get();
  };

  const float transform[] = {1, 0, 0, 1, 27, 9};
  const float size[] = {2, 3};
  const MaterialParamCopy param{"float", 1, "applied", 0};
  returns_with_mutex_held("resource_event took the mutex",
                          [&] { log.resource_event(ctx, "store", "hash", 1, "ok"); });
  returns_with_mutex_held("serve_event took the mutex",
                          [&] { log.serve_event(ctx, "http-get", "hash", 1, nullptr, 0, 200, false); });
  returns_with_mutex_held("canvas_item_set_default_texture_filter took the mutex",
                          [&] { log.canvas_item_set_default_texture_filter(ctx, 2, 1); });
  returns_with_mutex_held("canvas_item_set_default_texture_repeat took the mutex",
                          [&] { log.canvas_item_set_default_texture_repeat(ctx, 2, 1); });
  returns_with_mutex_held("viewport_set_default_texture_filter took the mutex",
                          [&] { log.viewport_set_default_texture_filter(ctx, 1, 1); });
  returns_with_mutex_held("viewport_set_default_texture_repeat took the mutex",
                          [&] { log.viewport_set_default_texture_repeat(ctx, 1, 1); });
  returns_with_mutex_held("canvas_item_set_material took the mutex",
                          [&] { log.canvas_item_set_material(ctx, 2, 3); });
  returns_with_mutex_held("canvas_item_set_use_parent_material took the mutex",
                          [&] { log.canvas_item_set_use_parent_material(ctx, 2, true); });
  returns_with_mutex_held("canvas_item_set_instance_shader_parameter took the mutex",
                          [&] { log.canvas_item_set_instance_shader_parameter(ctx, 2, "p", param); });
  returns_with_mutex_held("canvas_set_modulate took the mutex",
                          [&] { log.canvas_set_modulate(ctx, 4); });
  returns_with_mutex_held("canvas_light_attach_to_canvas took the mutex",
                          [&] { log.canvas_light_attach_to_canvas(ctx, 5, 4); });
  returns_with_mutex_held("viewport_remove_canvas took the mutex",
                          [&] { log.viewport_remove_canvas(ctx, 1, 4); });
  returns_with_mutex_held("viewport_set_global_canvas_transform took the mutex",
                          [&] { log.viewport_set_global_canvas_transform(ctx, 1, transform); });
  returns_with_mutex_held("viewport_set_canvas_stacking took the mutex",
                          [&] { log.viewport_set_canvas_stacking(ctx, 1, 4, 5, 6); });
  returns_with_mutex_held("canvas_set_item_mirroring took the mutex",
                          [&] { log.canvas_set_item_mirroring(ctx, 4, 2, size); });
  returns_with_mutex_held("canvas_set_item_repeat took the mutex",
                          [&] { log.canvas_set_item_repeat(ctx, 2, size, 4); });
  returns_with_mutex_held("canvas_set_parent took the mutex",
                          [&] { log.canvas_set_parent(ctx, 4, 6); });

  returns_with_mutex_held("emit_proxy took the mutex",
                          [&] { ResourceLogTestAccess::emit_proxy(log, ctx); });
  // A headless host's CanvasTexture is RID(): its create and setters change nothing in OFF.
  returns_with_mutex_held("canvas_texture_create(RID()) took the mutex",
                          [&] { log.canvas_texture_create(ctx, 0); });
  returns_with_mutex_held("canvas_texture_set_channel(RID()) took the mutex",
                          [&] { log.canvas_texture_set_channel(ctx, 0, 0, 7); });
  returns_with_mutex_held("canvas_texture_set_filter(RID()) took the mutex",
                          [&] { log.canvas_texture_set_filter(ctx, 0, 1); });
  returns_with_mutex_held("canvas_texture_set_repeat(RID()) took the mutex",
                          [&] { log.canvas_texture_set_repeat(ctx, 0, 1); });

  expect(log.active() && !log.wants_lines(), "start enables the registry with logging off");
  log.texture_2d_placeholder_create(ctx, 7);
  expect(log.texture_id(7) == 1, "a resource created in OFF receives a registry id");
  log.free_rid(ctx, 7);
  expect(log.texture_id(7) == 0, "free removes the id from the OFF registry");

  std::printf("OFF resource log: %d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
