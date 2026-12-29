// The standby table's slots.
//
// A capture in standby (`GRC_MODE=standby`, and every arm's frames before it) publishes a sparse
// shadow table: only the hooks that must see a call while nothing streams are installed, and every
// other ("hot") slot dispatches straight to the engine, so a standby seat runs none of the hot
// hooks' code. The standby set is, by RenderingServer method name:
//
//   - the late-arm registry's tracked slots: every hook that records into the registry (creates,
//     frees, the setters), so an arm finds every live resource;
//   - the shims' slots (canvas_texture_create, particles_create, skeleton_create in Canvas 2D
//     version 2, and free), so the game keeps using the same RID across arms;
//   - texture_set_path (D5: the reload path, recorded from LS4), planned always;
//   - draw: on a rendered host the shader clock advances only through the hooked draw
//     (rs_shader_clock.cpp), so without it TIME would freeze in standby.
//   - VS2: texture_proxy_create/_update, viewport_create and viewport_get_texture reach the
//     registry (its Viewport and TextureProxy kinds, recorded only when viewports are live) and so
//     are tracked slots by the first rule;
//   - canvas2d runs only: the root view's setters and the global shader parameter calls, whose
//     values cannot be read back from the server (root_view_hook, global_shader_hook).
//
// rs_standby_test (`standby-slot-census`) checks this list against hooks.cpp: a hook whose body
// reaches the registry or a shim is in the set, and nothing else but texture_set_path and draw.

#pragma once

#include <string>
#include <vector>

namespace grc {
namespace rs {

// True when the hook of method `name` sets a part of the root view that cannot be read back from
// the server (render-stream.md "Canvas 2D"): the root's cull mask and snap flags. A canvas2d run
// records these in the standby and lean tables too.
bool root_view_hook(const std::string &name);

// True when the hook of method `name` records a call that changes a global shader parameter
// (render-stream.md "Canvas 2D"). No such value can be read back from the server, so these hooks
// are installed only in a canvas2d run, record from load on and are in its standby table.
bool global_shader_hook(const std::string &name);

// True when the hook of RenderingServer method `name` is installed in the standby table.
// `canvas2d` adds the root view's setters and the global shader parameter calls; the set of a run
// without it is standby_hook_names().
bool standby_hook(const std::string &name, bool canvas2d = false);

// The whole set, sorted by name.
const std::vector<std::string> &standby_hook_names();

// GRC_STANDBY_FAULT (test only; never on the wire): the sabotages of LS1's checks.
//   full-table    the standby table is the armed table (fails `standby-hot-zero`)
//   drop-tracked  canvas_texture_create is left out of the standby table (fails
//                 `registry-live-bound` against the fixture's own create count)
//   no-draw       draw is left out of the standby table (fails the rendered clock leg)
enum class StandbyFault { None, FullTable, DropTracked, NoDraw };

// Parses the variable's value (null or empty: None). False, with `why`, for any other value.
bool parse_standby_fault(const char *value, StandbyFault *out, std::string *why);
const char *standby_fault_name(StandbyFault fault);

// The slot DropTracked leaves out.
inline constexpr const char *kStandbyDropTrackedHook = "canvas_texture_create";

// Whether the hook of method `name` goes in the standby table under `fault`.
bool standby_hook_under(const std::string &name, StandbyFault fault, bool canvas2d = false);

}  // namespace rs
}  // namespace grc
