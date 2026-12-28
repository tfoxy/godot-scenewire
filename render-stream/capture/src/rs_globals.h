// canvas2d: the calls that change a global shader parameter (render-stream.md "Canvas 2D"), as
// their hooks saw them.

#pragma once

#include <cstdint>
#include <string>

#include "rs_variant.h"

namespace grc {
namespace rs {

enum class GlobalShaderCall : std::uint8_t { Add, Remove, Set, SetOverride };

// The RenderingServer method name of `call`.
inline const char *global_shader_call_name(GlobalShaderCall call) {
  switch (call) {
    case GlobalShaderCall::Add: return "global_shader_parameter_add";
    case GlobalShaderCall::Remove: return "global_shader_parameter_remove";
    case GlobalShaderCall::Set: return "global_shader_parameter_set";
    case GlobalShaderCall::SetOverride: break;
  }
  return "global_shader_parameter_set_override";
}

struct GlobalShaderRecord {
  GlobalShaderCall call = GlobalShaderCall::Add;
  std::string name;
  std::int32_t type = 0;  // Add: the declared RenderingServer::GlobalShaderParameterType
  DecodedParam value;     // the call's Variant; default for Remove
};

}  // namespace rs
}  // namespace grc
