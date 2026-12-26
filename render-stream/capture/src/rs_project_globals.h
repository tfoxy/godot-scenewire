// canvas2d: GRC_GLOBALS=project, the loader's statement that no script has touched a global shader
// parameter yet. This side asks the engine for the project's `shader_globals/` settings and for the
// resources their samplers name; the rules that read them are rs_globals.h's. The capture loads no
// resource. Main thread only, and never under a capture lock.

#pragma once

namespace grc {
namespace rs {

// States the project's globals to the mirror, once, where the capture puts its hooks in.
// `at_load` says that this is at load, so that the hooks have seen every call since. Refused, and
// logged, when it is not, when a process frame has run, when a global call was seen or when the
// engine cannot be asked.
void project_globals_state(bool at_load);

// Looks up the stated samplers' resources again, which the engine loads after a listed extension's
// scene level. Cheap when nothing is left to find.
void project_globals_resolve();

}  // namespace rs
}  // namespace grc
