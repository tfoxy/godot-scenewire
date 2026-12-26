// The table of global shader parameters (src/rs_globals.h): which globals the host knows, and each
// declared type's value as Godot's material storage converts it. No engine is involved.

#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "rs_globals.h"

namespace {

using grc::rs::GlobalShaderCall;
using grc::rs::GlobalShaderRecord;
using grc::rs::GlobalsTable;
using grc::rs::GlobalType;
using grc::rs::GlobalValue;
using grc::rs::GlobalWire;
using grc::rs2::VariantType;
using Kind = GlobalValue::Kind;
using Floats = std::vector<double>;

int g_failures = 0;

void check(bool condition, const std::string &what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
    ++g_failures;
  }
}

GlobalValue of(Kind kind, Floats f = {}) {
  GlobalValue v;
  v.kind = kind;
  v.f = std::move(f);
  v.truthy = true;
  return v;
}
GlobalValue nil() {
  GlobalValue v = of(Kind::Nil);
  v.truthy = false;
  return v;
}
GlobalValue integer(std::int64_t i) {
  GlobalValue v = of(Kind::Int);
  v.i = i;
  v.truthy = i != 0;
  return v;
}
GlobalValue real(double d) {
  GlobalValue v = of(Kind::Float);
  v.d = d;
  v.truthy = d != 0.0;
  return v;
}
GlobalValue text(std::int64_t whole, double number, std::array<float, 4> color) {
  GlobalValue v = of(Kind::String);
  v.i = whole;
  v.d = number;
  v.color = color;
  return v;
}
GlobalValue array(std::vector<GlobalValue> elements, std::int64_t size = -1) {
  GlobalValue v = of(Kind::Array);
  v.size = size < 0 ? static_cast<std::int64_t>(elements.size()) : size;
  v.elements = std::move(elements);
  return v;
}
GlobalValue rid(Kind kind, std::uint64_t id) {
  GlobalValue v = of(kind);
  v.rid = id;
  v.truthy = id != 0;
  return v;
}

constexpr std::int32_t T(GlobalType type) { return static_cast<std::int32_t>(type); }

void call(GlobalsTable &table, GlobalShaderCall c, const std::string &name, std::int32_t type = 0,
          const GlobalValue &value = GlobalValue()) {
  table.apply(GlobalShaderRecord{c, name, type, value});
}
void add(GlobalsTable &t, const std::string &n, GlobalType type, const GlobalValue &v) {
  call(t, GlobalShaderCall::Add, n, T(type), v);
}
void set(GlobalsTable &t, const std::string &n, const GlobalValue &v) {
  call(t, GlobalShaderCall::Set, n, 0, v);
}
void override_(GlobalsTable &t, const std::string &n, const GlobalValue &v) {
  call(t, GlobalShaderCall::SetOverride, n, 0, v);
}
void remove(GlobalsTable &t, const std::string &n) { call(t, GlobalShaderCall::Remove, n); }

bool is(const std::optional<GlobalWire> &wire, VariantType type, const Floats &floats,
        std::int32_t n = 1) {
  if (!wire || wire->type != type || wire->n != n || wire->floats.size() != floats.size()) {
    return false;
  }
  for (std::size_t i = 0; i < floats.size(); ++i) {
    const bool nan = std::isnan(floats[i]);
    if (nan ? !std::isnan(wire->floats[i]) : wire->floats[i] != floats[i]) return false;
  }
  return true;
}
bool is_float(const GlobalsTable &t, const std::string &n, double v) {
  return is(t.value(n), VariantType::Float, {v});
}

// `value` given to a global declared `type`.
std::optional<GlobalWire> as(GlobalType type, const GlobalValue &value) {
  GlobalsTable table;
  table.state_project({});
  add(table, "g", type, value);
  return table.value("g");
}

void test_order_and_override() {
  GlobalsTable t;
  t.state_project({});
  set(t, "speed", real(9.0));  // undeclared: the engine refuses it
  check(!t.value("speed"), "a set before the add declares nothing");
  add(t, "speed", GlobalType::Float, real(1.0));
  check(is_float(t, "speed", 1.0), "and its value does not survive the add");
  override_(t, "speed", real(2.0));
  check(is_float(t, "speed", 2.0), "an override is what shaders see");
  set(t, "speed", real(3.0));
  check(is_float(t, "speed", 2.0), "a set under an override changes nothing seen");
  override_(t, "speed", nil());
  check(is_float(t, "speed", 3.0), "and a nil override gives the last set back");
  add(t, "speed", GlobalType::Int, integer(7));
  check(is_float(t, "speed", 3.0), "a second add of a declared name is refused");
  override_(t, "speed", rid(Kind::Object, 4));
  check(is_float(t, "speed", 3.0), "an Object override is refused and changes nothing");
  override_(t, "speed", real(5.0));
  remove(t, "speed");
  check(!t.value("speed") && t.known_type("speed") == -1, "a removed global is not sent");
  add(t, "speed", GlobalType::Vec2, of(Kind::Vector2, {1.0, 2.0}));
  check(is(t.value("speed"), VariantType::Vector2, {1.0, 2.0}) &&
            t.known_type("speed") == T(GlobalType::Vec2),
        "an add after the remove has its own type and no old override");
}

void test_without_the_statement() {
  GlobalsTable t;
  override_(t, "older", real(2.0));
  set(t, "older", real(3.0));
  check(!t.value("older"), "an override and a set prove no declaration");
  add(t, "older", GlobalType::Float, real(1.0));
  check(!t.value("older"), "nor does an add, which the engine refuses for a declared name");
  set(t, "older", real(4.0));
  check(!t.value("older"), "which stays unknown");
  add(t, "older", GlobalType::Float, real(1.0));
  check(!t.value("older"), "after another add too");
  remove(t, "older");
  check(!t.value("older"), "a remove leaves nothing to send");
  add(t, "older", GlobalType::Float, real(6.0));
  check(is_float(t, "older", 6.0), "but an add after an observed remove is known");
  remove(t, "older");
  add(t, "older", GlobalType::Int, integer(3));
  check(is(t.value("older"), VariantType::Int, {3}), "and again, with another type");
  GlobalsTable late;
  add(late, "g", GlobalType::Float, real(1.0));
  check(!late.state_project({}), "a statement after a call is refused");
  remove(late, "h");
  add(late, "i", GlobalType::Float, real(1.0));
  check(!late.value("g") && !late.value("i"), "and changes nothing");
}

void test_project_declarations() {
  GlobalsTable t;
  check(t.state_project({{"wind", T(GlobalType::Float), real(0.5)},
                         {"unloaded", T(GlobalType::Sampler2d), GlobalValue()}}),
        "the statement is taken before any call");
  check(is_float(t, "wind", 0.5), "a project global is known");
  check(!t.value("unloaded"), "a sampler whose resource cannot be told is not");
  override_(t, "unloaded", rid(Kind::Rid, 8));
  check(t.value("unloaded") && t.value("unloaded")->tex_rid == 8, "its override can be");
  override_(t, "unloaded", nil());
  check(!t.value("unloaded"), "until it is cleared");
  set(t, "unloaded", rid(Kind::Object, 9));
  check(t.value("unloaded") && t.value("unloaded")->tex_rid == 9, "a set tells the value");
  add(t, "wind", GlobalType::Int, integer(1));
  check(is_float(t, "wind", 0.5), "an add of a project name is refused");
  add(t, "new", GlobalType::Int, integer(1));
  check(is(t.value("new"), VariantType::Int, {1}), "any other name was absent, so an add proves it");
  check(t.declared() == std::vector<std::string>({"new", "unloaded", "wind"}), "names in order");
}

void test_samplers() {
  GlobalsTable t;
  t.state_project({});
  add(t, "tex", GlobalType::Sampler2d, rid(Kind::Rid, 5));
  auto wire = t.value("tex");
  check(wire && wire->type == VariantType::Rid && wire->tex_rid == 5 && wire->floats.empty(),
        "a sampler names its texture");
  override_(t, "tex", rid(Kind::Rid, 6));
  check(t.value("tex")->tex_rid == 6, "the override's texture wins");
  override_(t, "tex", integer(3));
  check(t.value("tex")->tex_rid == 5, "an override that is no RID leaves the value's texture");
  set(t, "tex", nil());
  wire = t.value("tex");
  check(wire && wire->type == VariantType::Nil && wire->tex_rid == 0, "no texture is nil");
  check(as(GlobalType::Sampler2d, rid(Kind::Object, 0))->type == VariantType::Nil,
        "an Object whose get_rid() gives no RID is nil");
  for (const GlobalType other : {GlobalType::Sampler2dArray, GlobalType::Sampler3d,
                                 GlobalType::SamplerCube, GlobalType::SamplerExternal}) {
    check(!as(other, rid(Kind::Rid, 5)), "another sampler type is left out");
  }
  check(!as(static_cast<GlobalType>(29), real(1)) && !as(static_cast<GlobalType>(-1), real(1)),
        "so is a type outside the engine's list");
  check(!as(GlobalType::Float, GlobalValue()), "and a value the host cannot read");
}

void test_names() {
  const char *declared[] = {"bool",  "bvec2",  "bvec3",  "bvec4",  "int",   "ivec2",
                            "ivec3", "ivec4",  "rect2i", "uint",   "uvec2", "uvec3",
                            "uvec4", "float",  "vec2",   "vec3",   "vec4",  "color",
                            "rect2", "mat2",   "mat3",   "mat4",   "transform_2d",
                            "transform",       "sampler2D"};
  const char *shader[] = {"bool",  "bvec2", "bvec3", "bvec4", "int",   "ivec2",    "ivec3",
                          "ivec4", "ivec4", "uint",  "uvec2", "uvec3", "uvec4",    "float",
                          "vec2",  "vec3",  "vec4",  "vec4",  "vec4",  "mat2",     "mat3",
                          "mat4",  "mat3",  "mat4",  "sampler2D"};
  for (std::int32_t i = 0; i < 25; ++i) {
    check(grc::rs::global_type_from_name(declared[i]) == i, std::string("type ") + declared[i]);
    check(std::string(grc::rs::global_shader_datatype(i)) == shader[i],
          std::string("shader type of ") + declared[i]);
  }
  check(grc::rs::global_type_from_name("Float") == -1 &&
            std::string(grc::rs::global_shader_datatype(-1)).empty(),
        "no type");
}

// What the wire needs from the table: the engine's name order, a stated value found later, a freed
// texture, and the textures that samplers draw.
void test_wire_needs() {
  using grc::rs::global_name_less;
  // U+10000 sorts below U+E000 in UTF-16, though its bytes are greater.
  check(global_name_less("\xf0\x90\x80\x80", "\xee\x80\x80") &&
            !global_name_less("\xee\x80\x80", "\xf0\x90\x80\x80") &&
            global_name_less("a", "ab") && !global_name_less("ab", "a") && !global_name_less("a", "a"),
        "names order by their UTF-16 code units");

  GlobalsTable t;
  t.state_project({{"late", T(GlobalType::Sampler2d), GlobalValue()},
                   {"known", T(GlobalType::Float), real(1)},
                   {"written", T(GlobalType::Sampler2d), GlobalValue()}});
  check(t.sampler_textures().empty(), "an unloaded sampler names no texture");
  check(t.resolve_stated("late", rid(Kind::Rid, 5)) && t.value("late")->tex_rid == 5,
        "a stated value that was not loaded is found later");
  check(!t.resolve_stated("late", rid(Kind::Rid, 6)) && t.value("late")->tex_rid == 5 &&
            !t.resolve_stated("known", real(2)) && !t.resolve_stated("absent", real(2)),
        "only an unknown stated value is");
  set(t, "written", rid(Kind::Rid, 7));
  check(!t.resolve_stated("written", rid(Kind::Rid, 8)) && t.value("written")->tex_rid == 7,
        "a call since the statement wins");

  override_(t, "written", rid(Kind::Rid, 9));
  check(t.sampler_textures() == std::vector<std::uint64_t>({5, 9}),
        "samplers draw the override's texture, else the value's");
  check(!t.texture_freed(0) && !t.texture_freed(123) && t.value("written")->tex_rid == 9,
        "a texture that no global holds changes nothing");
  check(t.texture_freed(9) && !t.value("written") && t.known_type("written") < 0,
        "a freed override texture draws white, which no value says");
  override_(t, "written", nil());
  check(t.value("written") && t.value("written")->tex_rid == 7, "the value under it is still known");
  check(t.texture_freed(7) && !t.value("written"), "a freed value texture too");
  check(t.sampler_textures() == std::vector<std::uint64_t>({5}), "and neither is listed");
  set(t, "written", rid(Kind::Rid, 10));
  check(t.value("written") && t.value("written")->tex_rid == 10, "a later set is known again");
}

// Every declared type of render-stream.md's table.
void test_every_type() {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();

  check(is(as(GlobalType::Bool, real(nan)), VariantType::Bool, {1}), "bool: NaN is true");
  check(is(as(GlobalType::Bool, nil()), VariantType::Bool, {0}), "bool: nil is false");
  check(is(as(GlobalType::Bvec2, integer(7)), VariantType::Int, {3}), "bvec2 keeps two bits");
  check(is(as(GlobalType::Bvec3, integer(-1)), VariantType::Int, {7}), "bvec3 keeps three");
  check(is(as(GlobalType::Bvec4, real(21.9)), VariantType::Int, {5}), "bvec4 keeps four");

  check(is(as(GlobalType::Int, integer(0x100000005LL)), VariantType::Int, {5}), "int truncates");
  check(is(as(GlobalType::Int, real(-2.9)), VariantType::Int, {-2}), "int from float");
  check(is(as(GlobalType::Int, text(12, 1.5, {})), VariantType::Int, {12}), "int from a string");
  check(is(as(GlobalType::Int, of(Kind::Vector2, {1, 2})), VariantType::Int, {0}),
        "int from a vector is 0");
  check(is(as(GlobalType::Uint, integer(-1)), VariantType::Int, {4294967295.0}), "uint wraps");
  check(is(as(GlobalType::Uint, real(4294967297.0)),
           VariantType::Int,
#if defined(__aarch64__) || defined(_M_ARM64)
           {4294967295.0}),
        "uint saturates");
  check(is(as(GlobalType::Int, real(nan)), VariantType::Int, {0}), "int of NaN");
  check(is(as(GlobalType::Int, real(inf)), VariantType::Int, {2147483647.0}), "int of infinity");
  check(is(as(GlobalType::Uint, real(nan)), VariantType::Int, {0}), "uint of NaN");
#else
           {1}),
        "uint keeps the low half");
  check(is(as(GlobalType::Int, real(nan)), VariantType::Int, {-2147483648.0}), "int of NaN");
  check(is(as(GlobalType::Int, real(inf)), VariantType::Int, {-2147483648.0}), "int of infinity");
  check(is(as(GlobalType::Uint, real(nan)), VariantType::Int, {0}), "uint of NaN");
#endif

  const GlobalValue numbers = array({integer(1), real(2.75), text(3, 3.5, {})});
  check(is(as(GlobalType::Ivec2, of(Kind::Vector2, {1.9, -1.9})), VariantType::Vector2i, {1, -1}),
        "ivec2 truncates a Vector2");
  check(is(as(GlobalType::Ivec2, of(Kind::Vector3i, {16777217, 2, 3})), VariantType::Vector2i,
           {16777216, 2}),
        "ivec2 of a Vector3i goes through Vector2");
  check(is(as(GlobalType::Uvec2, of(Kind::Vector2i, {-1, 16777217})), VariantType::Vector2i,
           {-1, 16777217}),
        "uvec2 keeps a Vector2i's bits");
  check(is(as(GlobalType::Ivec3, numbers), VariantType::Vector3i, {1, 2, 3}), "ivec3 of an array");
  check(is(as(GlobalType::Uvec3, of(Kind::Vector2i, {4, 5})), VariantType::Vector3i, {4, 5, 0}),
        "uvec3 of a shorter vector");
  check(is(as(GlobalType::Ivec4, of(Kind::Rect2, {1.5, 2, 3, 4})), VariantType::Vector4i,
           {1, 2, 3, 4}),
        "ivec4 of a Rect2");
  check(is(as(GlobalType::Uvec4, of(Kind::Vector4i, {16777217, 2, 3, 4})), VariantType::Vector4i,
           {16777217, 2, 3, 4}),
        "uvec4 of a Vector4i");
  check(is(as(GlobalType::Rect2i, of(Kind::Rect2, {0.5, 1.5, 4, 5})), VariantType::Rect2i,
           {0, 1, 4, 5}),
        "rect2i truncates a Rect2");
  check(is(as(GlobalType::Rect2i, of(Kind::Vector4i, {1, 2, 3, 4})), VariantType::Rect2i,
           {0, 0, 0, 0}),
        "rect2i takes rects only");

  check(is(as(GlobalType::Float, real(0.1)), VariantType::Float, {static_cast<float>(0.1)}),
        "float is binary32");
  check(is(as(GlobalType::Float, real(nan)), VariantType::Float, {nan}), "float keeps NaN");
  check(is(as(GlobalType::Float, real(1e39)), VariantType::Float, {inf}), "float overflows");
  check(is(as(GlobalType::Float, integer(16777217)), VariantType::Float, {16777216}),
        "float of a large int");
  check(is(as(GlobalType::Float, text(1, 1.5, {})), VariantType::Float, {1.5}),
        "float of a string");
  check(is(as(GlobalType::Vec2, of(Kind::Vector3i, {1, 2, 3})), VariantType::Vector2, {1, 2}),
        "vec2 of a Vector3i");
  check(is(as(GlobalType::Vec3, of(Kind::Color, {0.25, 0.5, 0.75, 1})), VariantType::Vector3,
           {0.25, 0.5, 0.75}),
        "vec3 of a Color");
  check(is(as(GlobalType::Vec4, of(Kind::Plane, {inf, -inf, nan, 2})), VariantType::Vector4,
           {inf, -inf, nan, 2}),
        "vec4 of a Plane");
  check(is(as(GlobalType::Vec4, of(Kind::Quaternion, {1, 2, 3, 4})), VariantType::Vector4,
           {1, 2, 3, 4}),
        "vec4 of a Quaternion");
  check(is(as(GlobalType::Vec4, array({real(1)})), VariantType::Vector4, {1, 0, 0, 0}),
        "vec4 of a short array");
  check(is(as(GlobalType::Vec4, real(1)), VariantType::Vector4, {0, 0, 0, 0}), "vec4 of a float");

  check(is(as(GlobalType::Color, of(Kind::Color, {0.25, 0.5, 0.75, 0.5})), VariantType::Color,
           {0.25, 0.5, 0.75, 0.5}),
        "color");
  check(is(as(GlobalType::Color, text(0, 0, {1, 0, 0, 1})), VariantType::Color, {1, 0, 0, 1}),
        "color of a string");
  check(is(as(GlobalType::Color, integer(0xff0000ffLL)), VariantType::Color, {1, 0, 0, 1}),
        "color of an int is Color::hex");
  check(is(as(GlobalType::Color, of(Kind::Vector4, {1, 1, 1, 1})), VariantType::Color,
           {0, 0, 0, 1}),
        "color of a vector is black");
  check(is(as(GlobalType::Rect2, of(Kind::Rect2i, {1, 2, 3, 4})), VariantType::Rect2,
           {1, 2, 3, 4}),
        "rect2 of a Rect2i");
  check(is(as(GlobalType::Rect2, of(Kind::Color, {1, 1, 1, 1})), VariantType::Rect2,
           {0, 0, 0, 0}),
        "rect2 takes rects only");

  const GlobalValue four = array({real(1), real(2), real(3), real(4)}, 6);
  check(is(as(GlobalType::Mat2, four), VariantType::PackedFloat32Array, {1, 2, 3, 4}, 4),
        "mat2 takes the first four");
  check(!as(GlobalType::Mat2, array({real(1), real(2), real(3)})),
        "a mat2 of fewer than four numbers is what the allocator held: left out");
  check(!as(GlobalType::Mat2, nil()), "so is a mat2 of no array");

  const Floats basis = {1, 2, 3, 4, 5, 6, 7, 8, 9};
  const Floats transform = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  check(is(as(GlobalType::Mat3, of(Kind::Basis, basis)), VariantType::Basis, basis), "mat3");
  check(is(as(GlobalType::Mat3, of(Kind::Transform3D, transform)), VariantType::Basis, basis),
        "mat3 of a Transform3D is its basis");
  // A half turn about z, from a quaternion of length 2.
  check(is(as(GlobalType::Mat3, of(Kind::Quaternion, {0, 0, 2, 0})), VariantType::Basis,
           {-1, 0, 0, 0, -1, 0, 0, 0, 1}),
        "mat3 of a Quaternion");
  check(is(as(GlobalType::Mat3, nil()), VariantType::Basis, {1, 0, 0, 0, 1, 0, 0, 0, 1}),
        "mat3 of nothing is the identity");

  // By column, with the origin last.
  const Floats projection = {1, 4, 7, 0, 2, 5, 8, 0, 3, 6, 9, 0, 10, 11, 12, 1};
  check(is(as(GlobalType::Mat4, of(Kind::Transform3D, transform)), VariantType::Projection,
           projection),
        "mat4 of a Transform3D");
  Floats sixteen;
  for (int i = 0; i < 16; ++i) sixteen.push_back(i);
  check(is(as(GlobalType::Mat4, of(Kind::Projection, sixteen)), VariantType::Projection, sixteen),
        "mat4");
  check(is(as(GlobalType::Mat4, real(1)), VariantType::Projection,
           {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}),
        "mat4 of nothing is the identity");

  const Floats flat = {1, 2, 3, 4, 5, 6};
  check(is(as(GlobalType::Transform2d, of(Kind::Transform2D, flat)), VariantType::Transform2D,
           flat),
        "transform_2d");
  check(is(as(GlobalType::Transform2d, of(Kind::Transform3D, transform)), VariantType::Transform2D,
           {1, 4, 2, 5, 10, 11}),
        "transform_2d of a Transform3D");
  check(is(as(GlobalType::Transform2d, nil()), VariantType::Transform2D, {1, 0, 0, 1, 0, 0}),
        "transform_2d of nothing is the identity");

  check(is(as(GlobalType::Transform, of(Kind::Transform3D, transform)), VariantType::Transform3D,
           transform),
        "transform");
  check(is(as(GlobalType::Transform, of(Kind::Transform2D, flat)), VariantType::Transform3D,
           {1, 3, 0, 2, 4, 0, 0, 0, 1, 5, 6, 0}),
        "transform of a Transform2D");
  check(is(as(GlobalType::Transform, of(Kind::Projection, projection)), VariantType::Transform3D,
           transform),
        "transform of a Projection");
  check(is(as(GlobalType::Transform, of(Kind::Basis, basis)), VariantType::Transform3D,
           {1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0}),
        "transform of a Basis");
}

// GRC_GLOBALS: what it may say, and when the statement cannot hold.
void test_project_statement() {
  bool project = true;
  check(grc::rs::parse_globals_statement("", &project) && !project, "no GRC_GLOBALS states nothing");
  check(grc::rs::parse_globals_statement("project", &project) && project, "project");
  for (const char *value : {"Project", "1", "off", "project "}) {
    check(!grc::rs::parse_globals_statement(value, &project), std::string("refused: ") + value);
  }
  using grc::rs::project_statement_refusal;
  check(project_statement_refusal(0, 0, true) == nullptr, "at load, before any frame or call");
  check(project_statement_refusal(1, 0, true) != nullptr, "a process frame has run");
  check(project_statement_refusal(-1, 0, true) != nullptr, "the frame count cannot be read");
  check(project_statement_refusal(0, 1, true) != nullptr, "a global call was seen");
  check(project_statement_refusal(0, 0, false) != nullptr, "the hooks went in after load");
}

grc::rs::ProjectGlobalSetting setting(const std::string &property, const std::string &type,
                                      GlobalValue value, const std::string &path = std::string()) {
  grc::rs::ProjectGlobalSetting out;
  out.property = property;
  out.has_type = out.has_value = true;
  out.type = type;
  out.value = std::move(value);
  out.path = path;
  return out;
}

// The `shader_globals/` settings, read as the engine's loader reads them.
void test_project_settings() {
  using grc::rs::ProjectGlobals;
  std::vector<std::string> asked;
  const grc::rs::CachedResource cached = [&asked](const std::string &path)
      -> std::optional<GlobalValue> {
    asked.push_back(path);
    if (path == "res://loaded.png") return rid(Kind::Object, 77);
    return std::nullopt;
  };
  auto no_type = setting("shader_globals/no_type", "float", real(1));
  no_type.has_type = false;
  auto no_value = setting("shader_globals/no_value", "float", real(1));
  no_value.has_value = false;
  const GlobalValue path = text(0, 0, {0, 0, 0, 1});
  const ProjectGlobals read = grc::rs::read_project_globals(
      {setting("application/config/name", "float", real(1)),
       setting("shader_globals_more/x", "float", real(1)), no_type, no_value,
       setting("shader_globals/odd", "vec5", real(1)), setting("shader_globals/", "float", real(1)),
       setting("shader_globals/speed", "float", integer(3), "3"),
       setting("shader_globals/nested/more", "int", integer(4), "4"),
       setting("shader_globals/twice", "float", real(1), "1.0"),
       setting("shader_globals/twice", "int", integer(9), "9"),
       setting("shader_globals/blank", "sampler2D", path, ""),
       setting("shader_globals/none", "sampler2D", nil(), "<null>"),
       setting("shader_globals/loaded", "sampler2D", path, "res://loaded.png"),
       setting("shader_globals/later", "sampler2DArray", path, "res://later.png")},
      cached);
  std::vector<std::string> names;
  for (const auto &declared : read.declared) names.push_back(declared.name);
  check(names == std::vector<std::string>{"speed", "nested", "twice", "blank", "none", "loaded",
                                          "later"},
        "what the engine leaves out is left out, and a name ends at a slash");
  check(asked == std::vector<std::string>{"res://loaded.png", "res://later.png"},
        "only a sampler's path is looked up, and neither an empty one nor nil");
  check(read.unresolved.size() == 1 && read.unresolved[0].name == "later" &&
            read.unresolved[0].path == "res://later.png",
        "a sampler that is not loaded is tried again");

  GlobalsTable table;
  check(table.state_project(read.declared), "the statement");
  const auto speed = table.value("speed");
  check(speed && speed->type == VariantType::Float && speed->floats == Floats{3.0},
        "a value is kept as the setting holds it and cast by the declared type");
  const auto twice = table.value("twice");
  check(twice && twice->type == VariantType::Float && twice->floats == Floats{9.0},
        "a name set twice keeps its first type and the later value");
  for (const char *name : {"blank", "none"}) {
    const auto sampler = table.value(name);
    check(sampler && sampler->type == VariantType::Nil, std::string("nil: ") + name);
  }
  const auto loaded = table.value("loaded");
  check(loaded && loaded->tex_rid == 77, "a loaded resource is the sampler's texture");
  check(!table.value("later"), "an unloaded one is unknown");
}

// The samplers the engine loads after the statement, and what a call does to them.
void test_project_samplers_resolved() {
  std::vector<grc::rs::ProjectSampler> unresolved;
  std::vector<GlobalsTable::Declaration> declared;
  const std::int32_t sampler = static_cast<std::int32_t>(GlobalType::Sampler2d);
  for (const char *name : {"found", "missing", "set", "removed", "added", "overridden"}) {
    unresolved.push_back({name, std::string("res://") + name});
    declared.push_back({name, sampler, GlobalValue()});
  }
  GlobalsTable table;
  check(table.state_project(declared), "the statement");
  table.apply({GlobalShaderCall::Set, "set", 0, rid(Kind::Rid, 5)});
  table.apply({GlobalShaderCall::Remove, "removed", 0, {}});
  table.apply({GlobalShaderCall::Remove, "added", 0, {}});
  table.apply({GlobalShaderCall::Add, "added", sampler, rid(Kind::Rid, 6)});
  table.apply({GlobalShaderCall::SetOverride, "overridden", 0, nil()});
  bool loaded = false;
  const grc::rs::CachedResource cached = [&loaded](const std::string &path)
      -> std::optional<GlobalValue> {
    if (!loaded || path == "res://missing") return std::nullopt;
    return rid(Kind::Object, 9);
  };
  const auto resolve = [&table](const std::string &name, const GlobalValue &value) {
    return table.resolve_stated(name, value);
  };
  check(grc::rs::resolve_project_samplers(&unresolved, cached, resolve).empty() &&
            unresolved.size() == 6,
        "nothing loaded: all are kept");
  loaded = true;
  check(grc::rs::resolve_project_samplers(&unresolved, cached, resolve) ==
            std::vector<std::string>{"found", "overridden"},
        "only names that no call has set, added or removed take the project's value");
  check(unresolved.size() == 1 && unresolved[0].name == "missing", "a found one is not tried again");
  check(table.value("found") && table.value("found")->tex_rid == 9, "resolved");
  check(table.value("set") && table.value("set")->tex_rid == 5, "a set stays");
  check(table.value("added") && table.value("added")->tex_rid == 6, "an add stays");
  check(!table.value("removed"), "a removed name stays absent");
}

}  // namespace

int main() {
  test_order_and_override();
  test_without_the_statement();
  test_project_declarations();
  test_samplers();
  test_names();
  test_every_type();
  test_wire_needs();
  test_project_statement();
  test_project_settings();
  test_project_samplers_resolved();
  if (g_failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("rs_globals: ok");
  return 0;
}
