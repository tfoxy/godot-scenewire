#pragma once

// P3-TM (protocol/render-stream.md "Transaction record"): the host's canvas shader time, as Godot
// 4.5.1's GLES3 rasterizer keeps it (drivers/gles3/rasterizer_gles3.cpp:97-107): every draw adds
// its `frame_step` (`RenderingServer::draw(.., frame_step)`) and wraps at
// `rendering/limits/time/time_rollover_secs`, in double. The rasterizer's total is not readable
// through RenderingServer, so the capture keeps the same sum.
//
// P3-CK: the source is the hooked `RenderingServer::draw` itself (hooks.cpp `hook_draw`, /10 only),
// so the clock adds exactly what GLES3 adds. The main loop passes `scaled_step = process_step *
// time_scale` taken BEFORE the physics clamp (main.cpp:4693-4694, :4710-4713): after an iteration
// longer than `max_physics_steps_per_frame` physics steps (a stall), the tree's process delta is
// clamped and the draw's step is not, so a sum of the tree's deltas (P3-TM's source) falls behind
// GLES3 by the stall's excess, for good. A script's `RenderingServer.force_draw(.., step)` reaches
// the hook too.
//
// The frame callback (after each iteration's draw, main.cpp:4839) still ticks: a host whose main
// loop has never drawn (headless: no draw path; Engine.get_frames_drawn() still 0) adds the tree's
// delta (Node.get_process_delta_time) every iteration, the time a rendered host drawing each
// iteration would have, as P3-TM did. A script's force_draw on such a host reaches the hook (its
// step, usually 0, is added) but does not count as drawing, since no iteration draws. Without the
// draw hook (a record without the `draw` slot, or GRC_SHADER_CLOCK_FAULT=tree-delta) the tick is
// P3-TM's whole clock: an iteration that drew (Engine.get_frames_drawn() moved) adds the tree's
// delta, which equals the draw's step unless the iteration was clamped.
//
// Exact when the extension's first frame callback is the host's first iteration (the extension
// is loaded at startup); an extension loaded later starts from 0 and logs the frames it missed.
//
// LAR7: the first tick also records where the clock began, so evidence shows a late start
// (result.json `stream.gate8.shader_clock`, the disarm `shader-clock:` line; nothing on the wire).
// `origin` is "startup" when the clock saw every step the engine summed: the first frame callback
// was the host's first iteration (Engine.get_process_frames() 0 there, because the frame callback
// runs before main.cpp:4852's increment), or every engine draw so far reached the draw hook. It is
// "late-load" otherwise: TIME ran on the host before the hooks existed and the clock never saw it.

#include <cstdint>
#include <string>

namespace grc {
namespace rs {

struct ShaderClock {
  double total = 0.0;
  double rollover = 3600.0;   // the project setting's default
  std::int64_t last_drawn = -1;
  std::int64_t start_drawn = -1;  // Engine.get_frames_drawn() at the first tick
  std::int64_t start_process_frames = -1;  // LAR7: Engine.get_process_frames() at the first tick
  std::uint64_t start_draws = 0;  // LAR7: hooked draws seen before the first tick
  std::uint64_t ticks = 0;
  std::uint64_t advanced = 0;
  bool available = true;      // false once a bind was missing (then total stays 0)
  std::string unavailable;    // the first missing bind
  bool draw_hooked = false;   // P3-CK: RenderingServer::draw is planned (hooks_plan)
  bool tree_delta_fault = false;  // GRC_SHADER_CLOCK_FAULT=tree-delta: ignore the draw hook
  std::uint64_t draws = 0;    // hooked draws seen (counted even under the fault)
  // LS1: engine draws since the first tick that the draw hook did not see, as of the latest tick
  // (the most it ever read): a standby table without draw shows here.
  std::int64_t later_missed = 0;
};

// The process-wide clock.
ShaderClock &shader_clock();

// Start a fresh attachment, retaining process-cached binds, project settings and hook capability.
void shader_clock_reset_attachment();

// One frame callback (every iteration, armed or not). Returns false when the clock is unavailable.
// `draws_only` leaves out the step of a host that has never drawn: a callback that runs before the
// iteration's draw cannot know yet whether the draw will add its own.
bool shader_clock_tick(bool draws_only = false);

// P3-CK: whether hooks_plan planned the draw hook (set before arming).
void shader_clock_set_draw_hooked(bool hooked);

// P3-CK: one hooked main-thread RenderingServer::draw with its frame_step.
void shader_clock_draw(double frame_step);

// "draw-hook" when the hooked draws are the clock's source, else "frame-callback".
const char *shader_clock_source();

// LAR7: "startup", "late-load", or "unticked" before the first tick (header comment).
const char *shader_clock_origin();

// LAR7: engine draws the clock never summed (frames drawn before the first tick that the draw hook
// did not see; LS1: plus those drawn since, up to the latest tick, that it did not see), or -1 when
// the hooked draws are not the source or no tick has run.
std::int64_t shader_clock_draws_missed();

}  // namespace rs
}  // namespace grc
