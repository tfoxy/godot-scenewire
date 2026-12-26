#include "rs_globals.h"

#include <algorithm>
#include <array>
#include <limits>

namespace grc {
namespace rs {

namespace {

using Kind = GlobalValue::Kind;

struct TypeNames {
  const char *declared;
  const char *shader;
};

constexpr TypeNames kTypes[] = {
    {"bool", "bool"},       {"bvec2", "bvec2"},     {"bvec3", "bvec3"},
    {"bvec4", "bvec4"},     {"int", "int"},         {"ivec2", "ivec2"},
    {"ivec3", "ivec3"},     {"ivec4", "ivec4"},     {"rect2i", "ivec4"},
    {"uint", "uint"},       {"uvec2", "uvec2"},     {"uvec3", "uvec3"},
    {"uvec4", "uvec4"},     {"float", "float"},     {"vec2", "vec2"},
    {"vec3", "vec3"},       {"vec4", "vec4"},       {"color", "vec4"},
    {"rect2", "vec4"},      {"mat2", "mat2"},       {"mat3", "mat3"},
    {"mat4", "mat4"},       {"transform_2d", "mat3"}, {"transform", "mat4"},
    {"sampler2D", "sampler2D"},
    {"sampler2DArray", "sampler2DArray"},
    {"sampler3D", "sampler3D"},
    {"samplerCube", "samplerCube"},
    {"samplerExternalOES", "samplerExternalOES"},
};
constexpr std::int32_t kTypeCount = sizeof(kTypes) / sizeof(kTypes[0]);

// --- the C++ conversions from floating point as the engine's build performs them. Out of range
// and NaN are undefined in C++, so the instruction decides: x86-64's cvttsd2si answers the
// smallest integer, arm64's fcvtz* saturates and answers 0 for NaN.

#if defined(__aarch64__) || defined(_M_ARM64)
template <typename T>
T saturate(double v) {
  if (v != v) return 0;
  if (v <= static_cast<double>(std::numeric_limits<T>::min())) return std::numeric_limits<T>::min();
  if (v >= static_cast<double>(std::numeric_limits<T>::max())) return std::numeric_limits<T>::max();
  return static_cast<T>(v);
}
std::int32_t to_i32(double v) { return saturate<std::int32_t>(v); }
std::uint32_t to_u32(double v) { return saturate<std::uint32_t>(v); }
std::int64_t to_i64(double v) { return saturate<std::int64_t>(v); }
#else
std::int64_t to_i64(double v) {
  constexpr double kTop = 9223372036854775808.0;  // 2^63
  if (!(v >= -kTop && v < kTop)) return std::numeric_limits<std::int64_t>::min();
  return static_cast<std::int64_t>(v);
}
std::int32_t to_i32(double v) {
  if (!(v > -2147483649.0 && v < 2147483648.0)) return std::numeric_limits<std::int32_t>::min();
  return static_cast<std::int32_t>(v);
}
// A 64-bit conversion, of which the low half is kept.
std::uint32_t to_u32(double v) { return static_cast<std::uint32_t>(to_i64(v)); }
#endif

// --- Variant's own casts (variant.h _to_int / _to_float). Every other type casts to zero.

std::int32_t int_of(const GlobalValue &v) {
  switch (v.kind) {
    case Kind::Bool:
    case Kind::Int:
    case Kind::String: return static_cast<std::int32_t>(static_cast<std::uint32_t>(v.i));
    case Kind::Float: return to_i32(v.d);
    default: return 0;
  }
}

std::uint32_t uint_of(const GlobalValue &v) {
  switch (v.kind) {
    case Kind::Bool:
    case Kind::Int:
    case Kind::String: return static_cast<std::uint32_t>(v.i);
    case Kind::Float: return to_u32(v.d);
    default: return 0;
  }
}

float float_of(const GlobalValue &v) {
  switch (v.kind) {
    case Kind::Bool:
    case Kind::Int: return static_cast<float>(v.i);
    case Kind::Float:
    case Kind::String: return static_cast<float>(v.d);
    default: return 0.0f;
  }
}

std::size_t vector_size(Kind kind) {
  switch (kind) {
    case Kind::Vector2:
    case Kind::Vector2i: return 2;
    case Kind::Vector3:
    case Kind::Vector3i: return 3;
    case Kind::Vector4:
    case Kind::Vector4i: return 4;
    default: return 0;
  }
}

// convert_to_vector<T> (variant_converters.h) for a float vector of `n` components: Quaternion,
// Plane, Rect2(i), Color, the vectors and the first `n` elements of an array; anything else is 0.
std::vector<double> float_vector(const GlobalValue &v, std::size_t n) {
  std::vector<double> out(n, 0.0);
  if (v.kind == Kind::Array) {
    for (std::size_t i = 0; i < std::min(n, v.elements.size()); ++i) out[i] = float_of(v.elements[i]);
    return out;
  }
  if (vector_size(v.kind) == 0 && v.kind != Kind::Quaternion && v.kind != Kind::Plane &&
      v.kind != Kind::Rect2 && v.kind != Kind::Rect2i && v.kind != Kind::Color) {
    return out;
  }
  for (std::size_t i = 0; i < std::min(n, v.f.size()); ++i) out[i] = static_cast<float>(v.f[i]);
  return out;
}

// The same for an integer vector.
std::vector<double> int_vector(const GlobalValue &v, std::size_t n) {
  std::vector<double> out(n, 0.0);
  if (v.kind == Kind::Array) {
    for (std::size_t i = 0; i < std::min(n, v.elements.size()); ++i) out[i] = int_of(v.elements[i]);
    return out;
  }
  const std::size_t source = vector_size(v.kind);
  if (source == 0 && v.kind != Kind::Quaternion && v.kind != Kind::Plane &&
      v.kind != Kind::Rect2 && v.kind != Kind::Rect2i && v.kind != Kind::Color) {
    return out;
  }
  // An integer vector is copied, except that Vector2i(Vector3i) and Vector2i(Vector4i) go through
  // Vector2 (Variant::operator Vector2i). Everything else is a float on the way.
  const bool integers = v.kind == Kind::Vector2i || v.kind == Kind::Vector3i ||
                        v.kind == Kind::Vector4i;
  const bool direct = integers && (n != 2 || source == 2);
  for (std::size_t i = 0; i < std::min(n, v.f.size()); ++i) {
    out[i] = direct ? to_i32(v.f[i]) : to_i32(static_cast<float>(v.f[i]));
  }
  return out;
}

using M9 = std::array<float, 9>;    // Basis, row by row
using M12 = std::array<float, 12>;  // Transform3D: the basis, then the origin

constexpr M9 kBasisIdentity = {1, 0, 0, 0, 1, 0, 0, 0, 1};

M9 basis_from_quaternion(const std::vector<double> &q) {
  const float x = static_cast<float>(q[0]);
  const float y = static_cast<float>(q[1]);
  const float z = static_cast<float>(q[2]);
  const float w = static_cast<float>(q[3]);
  const float d = x * x + y * y + z * z + w * w;
  const float s = 2.0f / d;
  const float xs = x * s, ys = y * s, zs = z * s;
  const float wx = w * xs, wy = w * ys, wz = w * zs;
  const float xx = x * xs, xy = x * ys, xz = x * zs;
  const float yy = y * ys, yz = y * zs, zz = z * zs;
  return {1.0f - (yy + zz), xy - wz, xz + wy, xy + wz, 1.0f - (xx + zz), yz - wx,
          xz - wy,          yz + wx, 1.0f - (xx + yy)};
}

M9 basis_of(const GlobalValue &v) {
  M9 out = kBasisIdentity;
  if (v.kind == Kind::Quaternion && v.f.size() == 4) return basis_from_quaternion(v.f);
  if ((v.kind == Kind::Basis || v.kind == Kind::Transform3D) && v.f.size() >= 9) {
    for (std::size_t i = 0; i < 9; ++i) out[i] = static_cast<float>(v.f[i]);
  }
  return out;
}

// Variant::operator Transform3D, which Projection's cast shares but for a Projection itself.
M12 transform_of(const GlobalValue &v) {
  M12 out = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
  if (v.kind == Kind::Transform3D && v.f.size() == 12) {
    for (std::size_t i = 0; i < 12; ++i) out[i] = static_cast<float>(v.f[i]);
  } else if (v.kind == Kind::Basis || v.kind == Kind::Quaternion) {
    const M9 basis = basis_of(v);
    std::copy(basis.begin(), basis.end(), out.begin());
  } else if (v.kind == Kind::Transform2D && v.f.size() == 6) {
    out[0] = static_cast<float>(v.f[0]);
    out[3] = static_cast<float>(v.f[1]);
    out[1] = static_cast<float>(v.f[2]);
    out[4] = static_cast<float>(v.f[3]);
    out[9] = static_cast<float>(v.f[4]);
    out[10] = static_cast<float>(v.f[5]);
  } else if (v.kind == Kind::Projection && v.f.size() == 16) {
    for (std::size_t row = 0; row < 3; ++row) {
      for (std::size_t column = 0; column < 3; ++column) {
        out[row * 3 + column] = static_cast<float>(v.f[column * 4 + row]);
      }
      out[9 + row] = static_cast<float>(v.f[12 + row]);
    }
  }
  return out;
}

std::vector<double> projection_of(const GlobalValue &v) {
  std::vector<double> out = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  if (v.kind == Kind::Projection && v.f.size() == 16) return v.f;
  if (v.kind != Kind::Transform3D && v.kind != Kind::Basis && v.kind != Kind::Quaternion &&
      v.kind != Kind::Transform2D) {
    return out;
  }
  const M12 t = transform_of(v);
  for (std::size_t row = 0; row < 3; ++row) {
    for (std::size_t column = 0; column < 3; ++column) out[column * 4 + row] = t[row * 3 + column];
    out[12 + row] = t[9 + row];
  }
  return out;
}

std::vector<double> transform2d_of(const GlobalValue &v) {
  if (v.kind == Kind::Transform2D && v.f.size() == 6) return v.f;
  if (v.kind == Kind::Transform3D && v.f.size() == 12) {
    return {v.f[0], v.f[3], v.f[1], v.f[4], v.f[9], v.f[10]};
  }
  return {1, 0, 0, 1, 0, 0};
}

std::vector<double> color_of(const GlobalValue &v) {
  if (v.kind == Kind::Color && v.f.size() == 4) return v.f;
  if (v.kind == Kind::String) return {v.color[0], v.color[1], v.color[2], v.color[3]};
  if (v.kind == Kind::Int) {  // Color::hex
    std::uint32_t hex = static_cast<std::uint32_t>(v.i);
    std::vector<double> out(4);
    for (std::size_t i = 4; i-- > 0; hex >>= 8) out[i] = static_cast<float>(hex & 0xff) / 255.0f;
    return out;
  }
  return {0, 0, 0, 1};
}

// Whether the value of a global of type `type` can be told from `v`.
bool castable(std::int32_t type, const GlobalValue &v) {
  if (v.kind == Kind::Unknown) return false;
  // Vector<float>::resize leaves the floats it adds as the allocator had them, so what the engine
  // draws for a mat2 given fewer than four numbers is not knowable.
  if (type == static_cast<std::int32_t>(GlobalType::Mat2)) {
    return v.kind == Kind::Array && v.size >= 4 && v.elements.size() == 4;
  }
  return true;
}

GlobalWire cast(std::int32_t type, const GlobalValue &v) {
  using rs2::VariantType;
  GlobalWire out;
  const auto wire = [&out](VariantType t, std::vector<double> floats) {
    out.type = t;
    out.floats = std::move(floats);
  };
  const auto uints = [&](std::uint32_t mask) {
    wire(VariantType::Int, {static_cast<double>(uint_of(v) & mask)});
  };
  switch (static_cast<GlobalType>(type)) {
    case GlobalType::Bool: wire(VariantType::Bool, {v.truthy ? 1.0 : 0.0}); break;
    case GlobalType::Bvec2: uints(0x3); break;
    case GlobalType::Bvec3: uints(0x7); break;
    case GlobalType::Bvec4: uints(0xf); break;
    case GlobalType::Int: wire(VariantType::Int, {static_cast<double>(int_of(v))}); break;
    case GlobalType::Uint: uints(0xffffffffu); break;
    case GlobalType::Ivec2:
    case GlobalType::Uvec2: wire(VariantType::Vector2i, int_vector(v, 2)); break;
    case GlobalType::Ivec3:
    case GlobalType::Uvec3: wire(VariantType::Vector3i, int_vector(v, 3)); break;
    case GlobalType::Ivec4:
    case GlobalType::Uvec4: wire(VariantType::Vector4i, int_vector(v, 4)); break;
    case GlobalType::Rect2i: {
      std::vector<double> r(4, 0.0);
      if ((v.kind == Kind::Rect2i || v.kind == Kind::Rect2) && v.f.size() == 4) {
        for (std::size_t i = 0; i < 4; ++i) r[i] = to_i32(v.f[i]);
      }
      wire(VariantType::Rect2i, std::move(r));
      break;
    }
    case GlobalType::Float: wire(VariantType::Float, {float_of(v)}); break;
    case GlobalType::Vec2: wire(VariantType::Vector2, float_vector(v, 2)); break;
    case GlobalType::Vec3: wire(VariantType::Vector3, float_vector(v, 3)); break;
    case GlobalType::Vec4: wire(VariantType::Vector4, float_vector(v, 4)); break;
    case GlobalType::Color: wire(VariantType::Color, color_of(v)); break;
    case GlobalType::Rect2: {
      std::vector<double> r(4, 0.0);
      if ((v.kind == Kind::Rect2 || v.kind == Kind::Rect2i) && v.f.size() == 4) {
        for (std::size_t i = 0; i < 4; ++i) r[i] = static_cast<float>(v.f[i]);
      }
      wire(VariantType::Rect2, std::move(r));
      break;
    }
    case GlobalType::Mat2: {
      std::vector<double> m;
      for (const GlobalValue &element : v.elements) m.push_back(float_of(element));
      wire(VariantType::PackedFloat32Array, std::move(m));
      out.n = 4;
      break;
    }
    case GlobalType::Mat3: {
      const M9 basis = basis_of(v);
      wire(VariantType::Basis, std::vector<double>(basis.begin(), basis.end()));
      break;
    }
    case GlobalType::Mat4: wire(VariantType::Projection, projection_of(v)); break;
    case GlobalType::Transform2d: wire(VariantType::Transform2D, transform2d_of(v)); break;
    case GlobalType::Transform: {
      const M12 t = transform_of(v);
      wire(VariantType::Transform3D, std::vector<double>(t.begin(), t.end()));
      break;
    }
    default: break;  // samplers are not values, and the caller takes no other type
  }
  return out;
}

// Variant::operator RID: an Object was asked get_rid() when it was read.
std::uint64_t rid_of(const GlobalValue &v) {
  return v.kind == Kind::Rid || v.kind == Kind::Object ? v.rid : 0;
}

}  // namespace

bool global_name_less(const std::string &a, const std::string &b) { return rs2::param_name_less(a, b); }

std::int32_t global_type_from_name(const std::string &text) {
  for (std::int32_t i = 0; i < kTypeCount; ++i) {
    if (text == kTypes[i].declared) return i;
  }
  return -1;
}

const char *global_shader_datatype(std::int32_t type) {
  return type >= 0 && type < kTypeCount ? kTypes[type].shader : "";
}

GlobalValue GlobalsTable::nil() {
  GlobalValue value;
  value.kind = Kind::Nil;
  value.type = "nil";
  return value;
}

void GlobalsTable::declare(const std::string &name, std::int32_t type, const GlobalValue &value) {
  globals_[name] = Global{type, value, nil()};
}

bool GlobalsTable::state_project(const std::vector<Declaration> &declared) {
  if (applied_) return false;
  stated_ = true;
  for (const Declaration &d : declared) {
    declare(d.name, d.type, d.value);
    globals_[d.name].stated = true;
  }
  return true;
}

bool GlobalsTable::resolve_stated(const std::string &name, const GlobalValue &value) {
  const auto found = globals_.find(name);
  if (found == globals_.end() || !found->second.stated ||
      found->second.value.kind != Kind::Unknown) {
    return false;
  }
  found->second.value = value;
  return true;
}

bool GlobalsTable::texture_freed(std::uint64_t rid) {
  if (rid == 0) return false;
  bool held = false;
  for (auto &entry : globals_) {
    Global &global = entry.second;
    if (global.type != static_cast<std::int32_t>(GlobalType::Sampler2d)) continue;
    for (GlobalValue *value : {&global.value, &global.override_value}) {
      if (rid_of(*value) == rid) {
        value->kind = Kind::Unknown;
        held = true;
      }
    }
  }
  return held;
}

std::vector<std::uint64_t> GlobalsTable::sampler_textures() const {
  std::vector<std::uint64_t> out;
  for (const auto &entry : globals_) {
    if (entry.second.type != static_cast<std::int32_t>(GlobalType::Sampler2d) ||
        known_type(entry.first) < 0) {
      continue;
    }
    std::uint64_t rid = rid_of(entry.second.override_value);
    if (rid == 0) rid = rid_of(entry.second.value);
    if (rid != 0) out.push_back(rid);
  }
  return out;
}

void GlobalsTable::apply(const GlobalShaderRecord &record) {
  applied_ = true;
  const auto found = globals_.find(record.name);
  switch (record.call) {
    case GlobalShaderCall::Add:
      // The engine refuses an add of a declared name and returns nothing, so without the statement
      // an add proves a declaration only for a name that is known to be absent.
      if (found == globals_.end() && (absent_.erase(record.name) != 0 || stated_)) {
        declare(record.name, record.type, record.value);
      }
      break;
    case GlobalShaderCall::Remove:
      if (found != globals_.end()) globals_.erase(found);
      if (!stated_) absent_.insert(record.name);
      break;
    case GlobalShaderCall::Set:
      if (found != globals_.end()) {
        found->second.value = record.value;
        found->second.stated = false;
      }
      break;
    case GlobalShaderCall::SetOverride:
      // The engine refuses an Object here and keeps the override it had.
      if (found != globals_.end() && record.value.kind != Kind::Object) {
        found->second.override_value = record.value;
      }
      break;
  }
}

std::int32_t GlobalsTable::known_type(const std::string &name) const {
  const auto found = globals_.find(name);
  if (found == globals_.end()) return -1;
  const Global &global = found->second;
  const Kind override_kind = global.override_value.kind;
  if (global.type == static_cast<std::int32_t>(GlobalType::Sampler2d)) {
    // An override that names no texture leaves the value's (material_storage.cpp update_textures).
    if (override_kind == Kind::Unknown) return -1;
    return rid_of(global.override_value) != 0 || global.value.kind != Kind::Unknown ? global.type
                                                                                     : -1;
  }
  // The other samplers and anything outside the engine's list have no wire type.
  if (global.type < 0 || global.type > static_cast<std::int32_t>(GlobalType::Transform)) return -1;
  return castable(global.type, override_kind != Kind::Nil ? global.override_value : global.value)
             ? global.type
             : -1;
}

std::optional<GlobalWire> GlobalsTable::value(const std::string &name) const {
  if (known_type(name) < 0) return std::nullopt;
  const Global &global = globals_.at(name);
  if (global.type == static_cast<std::int32_t>(GlobalType::Sampler2d)) {
    GlobalWire out;
    out.tex_rid = rid_of(global.override_value);
    if (out.tex_rid == 0) out.tex_rid = rid_of(global.value);
    if (out.tex_rid != 0) out.type = rs2::VariantType::Rid;
    return out;
  }
  return cast(global.type, global.override_value.kind != Kind::Nil ? global.override_value
                                                                  : global.value);
}

std::vector<std::string> GlobalsTable::declared() const {
  std::vector<std::string> out;
  out.reserve(globals_.size());
  for (const auto &entry : globals_) out.push_back(entry.first);
  return out;
}

namespace {

constexpr const char kProjectGlobalPrefix[] = "shader_globals/";

GlobalValue nil_value() {
  GlobalValue value;
  value.kind = Kind::Nil;
  value.type = "nil";
  return value;
}

}  // namespace

bool parse_globals_statement(const std::string &value, bool *project) {
  *project = value == "project";
  return value.empty() || *project;
}

const char *project_statement_refusal(std::int64_t process_frames, std::uint64_t calls_seen,
                                      bool at_load) {
  if (!at_load) return "the global shader hooks were not installed at load";
  if (process_frames < 0) return "the process frame count cannot be read";
  if (process_frames > 0) return "a process frame has run";
  if (calls_seen > 0) return "a global shader parameter call was seen";
  return nullptr;
}

bool is_project_global(const std::string &property) {
  return property.rfind(kProjectGlobalPrefix, 0) == 0;
}

ProjectGlobals read_project_globals(const std::vector<ProjectGlobalSetting> &settings,
                                    const CachedResource &cached) {
  ProjectGlobals out;
  for (const ProjectGlobalSetting &setting : settings) {
    if (!is_project_global(setting.property) || !setting.has_type || !setting.has_value) continue;
    // The engine's name is the part up to the next slash (String::get_slicec('/', 1)). An empty
    // one is a name no shader can spell.
    const std::size_t start = sizeof(kProjectGlobalPrefix) - 1;
    const std::size_t end = setting.property.find('/', start);
    const std::string name = setting.property.substr(
        start, end == std::string::npos ? std::string::npos : end - start);
    const std::int32_t type = global_type_from_name(setting.type);
    if (name.empty() || type < 0) continue;
    GlobalValue value = setting.value;
    std::string path;
    if (type >= static_cast<std::int32_t>(GlobalType::Sampler2d)) {
      // The engine loads String(value): nothing for an empty path, and for nil, which it spells
      // "<null>".
      if (setting.value.kind == Kind::Nil || setting.path.empty()) {
        value = nil_value();
      } else if (const std::optional<GlobalValue> found = cached(setting.path)) {
        value = *found;
      } else {
        value = GlobalValue();
        path = setting.path;
      }
    }
    const auto declared =
        std::find_if(out.declared.begin(), out.declared.end(),
                     [&name](const GlobalsTable::Declaration &d) { return d.name == name; });
    // A name set twice keeps its first type and takes the later value, as the engine's loader.
    if (declared == out.declared.end()) {
      out.declared.push_back({name, type, value});
    } else {
      declared->value = value;
    }
    out.unresolved.erase(
        std::remove_if(out.unresolved.begin(), out.unresolved.end(),
                       [&name](const ProjectSampler &s) { return s.name == name; }),
        out.unresolved.end());
    if (!path.empty()) out.unresolved.push_back({name, path});
  }
  return out;
}

std::vector<std::string> resolve_project_samplers(
    std::vector<ProjectSampler> *unresolved, const CachedResource &cached,
    const std::function<bool(const std::string &name, const GlobalValue &value)> &resolve) {
  std::vector<std::string> taken;
  std::vector<ProjectSampler> left;
  for (ProjectSampler &sampler : *unresolved) {
    const std::optional<GlobalValue> found = cached(sampler.path);
    if (!found) {
      left.push_back(std::move(sampler));
    } else if (resolve(sampler.name, *found)) {
      taken.push_back(sampler.name);
    }
  }
  *unresolved = std::move(left);
  return taken;
}

}  // namespace rs
}  // namespace grc
