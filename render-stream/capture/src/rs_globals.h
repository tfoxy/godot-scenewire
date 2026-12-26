// canvas2d: global shader parameters (render-stream.md "Canvas 2D"): the calls that change them as
// their hooks saw them, the table the host keeps of them, and the conversion of a value by the
// declared type, as Godot's material storage converts it.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "rs2_snapshot_material.h"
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
  GlobalValue value;      // the call's Variant; default for Remove
};

// RenderingServer::GlobalShaderParameterType, in the engine's order.
enum class GlobalType : std::int32_t {
  Bool, Bvec2, Bvec3, Bvec4, Int, Ivec2, Ivec3, Ivec4, Rect2i, Uint, Uvec2, Uvec3, Uvec4, Float,
  Vec2, Vec3, Vec4, Color, Rect2, Mat2, Mat3, Mat4, Transform2d, Transform, Sampler2d,
  Sampler2dArray, Sampler3d, SamplerCube, SamplerExternal,
};

// The declared type that ProjectSettings `shader_globals/<name>` spells `text`; -1 for no type.
std::int32_t global_type_from_name(const std::string &text);

// The order the stream lists global names in: that of their UTF-16 code units, which is how the
// receivers compare names.
bool global_name_less(const std::string &a, const std::string &b);

// The type a shader has to declare `global uniform` with to read a global of type `type`
// (RenderingServer::global_shader_uniform_type_get_shader_datatype); "" for no type.
const char *global_shader_datatype(std::int32_t type);

// A global's wire value. A sampler's `tex_rid` is the RenderingServer texture it names, for the
// caller to map to the texture table; `type` is Nil when it has none.
struct GlobalWire {
  rs2::VariantType type = rs2::VariantType::Nil;
  std::int32_t n = 1;
  std::vector<double> floats;
  std::uint64_t tex_rid = 0;
};

// A shader that a change of the known globals judged again, for the resource log to count the
// versions the mirror counted.
struct GlobalShaderVerdict {
  std::uint64_t shader_rid = 0;
  std::vector<std::uint64_t> material_rids;  // the materials that took a new version with it
  bool known = false;                        // the mirror still has the shader
  std::string reason;                        // its refusal now; "" is ok
};

// The host's table of globals. A name is in it only when its declaration is known.
class GlobalsTable {
 public:
  struct Declaration {
    std::string name;
    std::int32_t type = 0;
    GlobalValue value;  // Kind::Unknown when it cannot be told (a sampler that is not loaded)
  };

  // The loader's statement that no script set, added, removed or overrode a global before the
  // capture was loaded: `declared` is then every declaration there is, and any other name is known
  // to be absent. False, changing nothing, when a call has been applied already.
  bool state_project(const std::vector<Declaration> &declared);

  // One call, by the engine's rules (material_storage.cpp global_shader_parameter_*).
  void apply(const GlobalShaderRecord &record);

  // A stated declaration's value, found after the statement: a sampler whose resource the engine
  // had not loaded yet. False, changing nothing, when the value is known already, or a call has
  // set, removed or added the name since.
  bool resolve_stated(const std::string &name, const GlobalValue &value);

  // The engine has freed the texture `rid`. A sampler that holds it draws plain white from then
  // on, whatever its hint (material_storage.cpp update_textures), and no value says that, so the
  // value that holds it is unknown. True when a global held it.
  bool texture_freed(std::uint64_t rid);

  // The textures that known sampler globals draw.
  std::vector<std::uint64_t> sampler_textures() const;

  // The declared type of `name` when the host knows its declaration and the value shaders see; -1
  // otherwise, and then the global is left out of the stream.
  std::int32_t known_type(const std::string &name) const;

  // The value shaders see, or nothing where known_type() is -1.
  std::optional<GlobalWire> value(const std::string &name) const;

  // Every declared name, known value or not, in name order.
  std::vector<std::string> declared() const;

 private:
  struct Global {
    std::int32_t type = 0;
    GlobalValue value;
    GlobalValue override_value;
    bool stated = false;  // the statement's value: no call has set, removed or added the name
  };
  static GlobalValue nil();
  void declare(const std::string &name, std::int32_t type, const GlobalValue &value);

  std::map<std::string, Global> globals_;
  // Without the statement: the names whose removal was seen and that nothing has added since, the
  // only names that an add proves.
  std::set<std::string> absent_;
  bool stated_ = false;
  bool applied_ = false;
};

// GRC_GLOBALS: absent (empty), or `project`, the loader's statement (streaming-host.md). False for
// any other value.
bool parse_globals_statement(const std::string &value, bool *project);

// Why the loader's statement cannot hold, or null when it can. `process_frames` is
// Engine.get_process_frames(), negative when it cannot be read; `calls_seen` the global calls the
// hooks have recorded; `at_load` that the hooks went in as the capture was loaded.
const char *project_statement_refusal(std::int64_t process_frames, std::uint64_t calls_seen,
                                      bool at_load);

// A ProjectSettings `shader_globals/<name>` setting, as the engine's loader meets it
// (material_storage.cpp global_shader_parameters_load_settings).
struct ProjectGlobalSetting {
  std::string property;  // the setting's whole name
  bool has_type = false;
  bool has_value = false;
  std::string type;   // String(setting["type"])
  GlobalValue value;  // setting["value"]
  std::string path;   // String(setting["value"]): the resource a sampler names
};

// Whether the loader reads the setting `property` at all.
bool is_project_global(const std::string &property);

// The value of the resource that `path` names when the engine holds it loaded; nothing otherwise.
using CachedResource = std::function<std::optional<GlobalValue>(const std::string &path)>;

struct ProjectSampler {
  std::string name;
  std::string path;
};

struct ProjectGlobals {
  std::vector<GlobalsTable::Declaration> declared;
  std::vector<ProjectSampler> unresolved;  // declared, the value unknown until the resource is found
};

// The declarations that the engine's loader makes of `settings`, which are in the order of the
// project's property list. It leaves out what the engine leaves out: a setting without a type or a
// value, and a type it does not know.
ProjectGlobals read_project_globals(const std::vector<ProjectGlobalSetting> &settings,
                                    const CachedResource &cached);

// Looks up each unresolved sampler again and gives those found to `resolve`
// (GlobalsTable::resolve_stated). A found one is not looked up again, whether or not `resolve` took
// it. Returns the names it took.
std::vector<std::string> resolve_project_samplers(
    std::vector<ProjectSampler> *unresolved, const CachedResource &cached,
    const std::function<bool(const std::string &name, const GlobalValue &value)> &resolve);

}  // namespace rs
}  // namespace grc
