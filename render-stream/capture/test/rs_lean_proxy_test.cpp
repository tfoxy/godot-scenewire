// Exercise the actual vtable thunks, including internal shader adoption, without a Godot host.
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "fake_godot_iface.h"
#include "hooks.h"
#include "rs_adopt.h"
#include "rs_mirror.h"
#include "rs_registry.h"
#include "rs_resource_log.h"
#include "rs_standby.h"
#include "rs_variant.h"

namespace grc {
namespace rs {
struct ResourceLogTestAccess {
  static const ResourceLog::ShaderEntry *shader(ResourceLog &log, std::uint64_t rid) {
    return log.find_shader(rid);
  }
  static std::uint64_t material_version(ResourceLog &log, std::uint64_t rid) {
    const auto *material = log.find_material(rid);
    return material == nullptr ? 0 : material->version;
  }
};
#if !SCENEWIRE_DEV_PATHS
// The library keeps no hook log lines without developer paths, so this program has none to take.
std::string ResourceLog::take_lines() { return {}; }
#endif
}  // namespace rs
}  // namespace grc

namespace {
struct Rid { std::uint64_t id; };
int failures = 0, checks = 0, creates = 0, updates = 0, sizes = 0, replaces = 0, frees = 0;
void expect(bool ok, const char *what) {
  ++checks;
  if (!ok) { ++failures; std::fprintf(stderr, "FAIL %s\n", what); }
}
Rid create(void *, Rid) { ++creates; return {101}; }
void update(void *, Rid, Rid) { ++updates; }
void size(void *, Rid, int, int) { ++sizes; }
void replace(void *, Rid, Rid) { ++replaces; }
void free_rid(void *, Rid) { ++frees; }
int shadings = 0;
void shading_original(void *, Rid, const float *, float) { ++shadings; }

int shader_empty_creates = 0, shader_code_creates = 0;
std::uint64_t shader_freed = 0;
Rid shader_empty(void *) { ++shader_empty_creates; return {701}; }
Rid shader_code(void *, const void *, const void *) { ++shader_code_creates; return {702}; }
void shader_free(void *, Rid rid) { shader_freed = rid.id; }
GDExtensionInt shader_utf8(GDExtensionConstStringPtr ptr, char *out, GDExtensionInt size) {
  const auto &text = *static_cast<const std::string *>(ptr);
  if (out != nullptr) std::memcpy(out, text.data(), static_cast<std::size_t>(size));
  return static_cast<GDExtensionInt>(text.size());
}

void test_internal_shader(bool create_hooked) {
  using namespace grc;
  Calibration calib;
  calib.slots = {{"shader_create_from_code", 1}, {"free", 2}};
  if (create_hooked) calib.slots.emplace_back("shader_create", 0);
  HookPlan plan;
  hooks_plan(calib, &plan);
  // The same engine address point backs all three published tables. A missing optional
  // shader_create slot remains the engine function, as with an older calibration.
  void *table[] = {nullptr, nullptr, reinterpret_cast<void *>(&shader_empty),
                   reinterpret_cast<void *>(&shader_code), reinterpret_cast<void *>(&shader_free)};
  struct Server { void **vptr; } server{table + 2};
  ShadowVtable shadow;
  std::string error;
  expect(shadow.build(&server, 3, plan.replacements, &error), "shader fake vtable builds");
  expect(shadow.publish(ShadowVtable::Table::Armed), "shader fake vtable arms");
  fake::world().overrides["RenderingServer.shader_create"] =
      [](fake::Object *self, const GDExtensionConstTypePtr *, void *ret) {
        auto *s = reinterpret_cast<Server *>(self);
        *static_cast<Rid *>(ret) = reinterpret_cast<Rid (*)(void *)>(s->vptr[0])(s);
      };
  hooks_attachment_open();
  const std::string code = "shader_type canvas_item;\n// preprocessed include: \xc3\xa9\n";
  std::string recorded;
  std::uint64_t recorded_rid = 0;
  shader_empty_creates = shader_code_creates = 0;
  shader_freed = 0;
  hooks_internal_begin(&recorded, &recorded_rid);
  const auto rid = reinterpret_cast<Rid (*)(void *, const void *, const void *)>(server.vptr[1])(
      &server, &code, nullptr);
  reinterpret_cast<void (*)(void *, Rid)>(server.vptr[2])(&server, rid);
  hooks_internal_end();
  expect(recorded == code, "internal shader records exact preprocessed UTF-8 code");
  expect(shader_code_creates == 0, "internal shader never calls original create_from_code");
  expect(shader_empty_creates == 1, "internal shader calls original empty create once");
  expect(rid.id == 701 && recorded_rid == 701, "internal shader returns original empty RID");
  expect(shader_freed == 701, "internal shader free reaches server with empty RID");
  expect(rs::registry_stats().entries == 0, "internal shader bypasses create registry");

  // Ordinary calls must retain the original create-from-code path and its RID.
  const int before_code = shader_code_creates, before_empty = shader_empty_creates;
  const auto ordinary = reinterpret_cast<Rid (*)(void *, const void *, const void *)>(server.vptr[1])(
      &server, &code, nullptr);
  expect(ordinary.id == 702 && shader_code_creates == before_code + 1 &&
             shader_empty_creates == before_empty,
         "ordinary shader still calls original create_from_code");
  rs::registry_note_free(ordinary.id);
  bool was_shadow = false, restored = false;
  expect(shadow.disarm(&was_shadow, &restored) && was_shadow && restored,
         "shader fake vtable restores engine");
  hooks_attachment_close();
}

// A String as Godot holds one: a pointer to immutable text. Assigning a String moves the pointer; a
// copy keeps the text it was made from.
using SharedText = const std::string *;
const std::string text_given(2582, 'a'), text_mid_read(3080, 'b'), text_mid_call(4096, 'c');
SharedText shader_member = nullptr;  // the engine Shader's own String, which the hooks are passed
void shared_copy(GDExtensionUninitializedTypePtr dest, const GDExtensionConstTypePtr *args) {
  *static_cast<SharedText *>(dest) = *static_cast<const SharedText *>(args[0]);
}
// Another thread's Shader::set_code lands right after each length read. Like the engine, a fill
// writes at most `size` bytes and returns the full length.
GDExtensionInt shared_utf8(GDExtensionConstStringPtr ptr, char *out, GDExtensionInt size) {
  const std::string &text = **static_cast<const SharedText *>(ptr);
  const auto length = static_cast<GDExtensionInt>(text.size());
  if (out == nullptr) {
    shader_member = &text_mid_read;
  } else {
    std::memcpy(out, text.data(), static_cast<std::size_t>(length < size ? length : size));
  }
  return length;
}
Rid replacing_create(void *, const void *, const void *) { shader_member = &text_mid_call; return {801}; }
void replacing_set_code(void *, Rid, const void *) { shader_member = &text_mid_call; }

void test_shader_text_replaced_mid_hook() {
  using namespace grc;
  Calibration calib;
  calib.slots = {{"shader_create_from_code", 0}, {"shader_set_code", 1}};
  HookPlan plan;
  hooks_plan(calib, &plan);
  void *table[] = {nullptr, nullptr, reinterpret_cast<void *>(&replacing_create),
                   reinterpret_cast<void *>(&replacing_set_code)};
  struct Server { void **vptr; } server{table + 2};
  ShadowVtable shadow;
  std::string error;
  expect(shadow.build(&server, 2, plan.replacements, &error), "replaced shader text: vtable builds");
  expect(shadow.publish(ShadowVtable::Table::Armed), "replaced shader text: vtable arms");
  const auto old_utf8 = g_iface.string_to_utf8_chars;
  const auto old_constructor = g_iface.variant_get_ptr_constructor;
  g_iface.string_to_utf8_chars = &shared_utf8;
  g_iface.variant_get_ptr_constructor = [](GDExtensionVariantType type, int32_t index) {
    return type == GDEXTENSION_VARIANT_TYPE_STRING && index == 1 ? &shared_copy
                                                                 : GDExtensionPtrConstructor(nullptr);
  };
  hooks_attachment_open();
  rs::mirror_enable(true);
  rs::resource_log().start(0, 0, false);

  const auto carries_given_text = [](const char *payload_label, const char *registry_label) {
    std::string payload;
    expect(rs::mirror_instance().shader_code_of(801, &payload) && payload == text_given, payload_label);
    rs::RegistryShader entry;
    expect(rs::registry_shader(801, &entry) && entry.code != nullptr &&
               rs::decode_string(entry.code.get()) == text_given,
           registry_label);
  };
  shader_member = &text_given;
  reinterpret_cast<Rid (*)(void *, const void *, const void *)>(server.vptr[0])(&server, &shader_member,
                                                                                nullptr);
  carries_given_text("created shader's payload is the whole text it was given",
                     "created shader's registry entry is the whole text it was given");

  // Clear both records, so the second pair of checks reads what shader_set_code recorded.
  rs::registry_note_shader_code(801, nullptr);
  rs::mirror_instance().shader_set_code(801, rs::ShaderCodeInput(), 0);
  shader_member = &text_given;
  reinterpret_cast<void (*)(void *, Rid, const void *)>(server.vptr[1])(&server, {801}, &shader_member);
  carries_given_text("set shader code's payload is the whole text it was given",
                     "set shader code's registry entry is the whole text it was given");

  rs::resource_log().stop();
  rs::mirror_enable(false);
  rs::registry_note_free(801);
  bool was_shadow = false, restored = false;
  expect(shadow.disarm(&was_shadow, &restored) && was_shadow && restored,
         "replaced shader text: vtable restores engine");
  hooks_attachment_close();
  g_iface.string_to_utf8_chars = old_utf8;
  g_iface.variant_get_ptr_constructor = old_constructor;
}

void test_late_version_plans() {
  using namespace grc;
  // Supply both complete families, including the two hooks that bypass standby. Unrelated
  // required hooks are intentionally absent: this only inspects the resulting replacements.
  Calibration calib;
  for (const auto &name : rs::standby_hook_names()) {
    if (name.find("multimesh_") == 0 || name.find("particles_") == 0) {
      calib.slots.emplace_back(name, static_cast<int64_t>(calib.slots.size()));
    }
  }
  for (const char *name : {"multimesh_set_physics_interpolated", "particles_emit"}) {
    calib.slots.emplace_back(name, static_cast<int64_t>(calib.slots.size()));
  }
#ifdef _WIN32
  _putenv_s("GRC_STREAM_VERSION", "24");
#else
  setenv("GRC_STREAM_VERSION", "24", 1);
#endif
  HookPlan plan;
  hooks_plan(calib, &plan);
  expect(hooks_multimesh_planned() && hooks_particles_planned(),
         "late stream version plans both complete hook families");
  expect(plan.replacements.size() == 45, "all 12 multimesh and 33 particle hooks planned");
  for (const auto &slot : calib.slots) {
    const SlotReplacement *replacement = nullptr;
    for (const auto &candidate : plan.replacements) {
      if (candidate.index == static_cast<size_t>(slot.second)) replacement = &candidate;
    }
    const std::string label = slot.first;
    expect(replacement && replacement->hook, (label + " has an armed hook").c_str());
    expect(replacement && replacement->standby == rs::standby_hook(slot.first),
           (label + " keeps its standby plan").c_str());
    // Lean keeps descriptors, while payload/instance mutations stay with the engine.
    const bool lean = slot.first == "multimesh_create" ||
                      slot.first == "multimesh_allocate_data" ||
                      slot.first == "multimesh_set_mesh" ||
                      (slot.first.find("particles_") == 0 &&
                       slot.first != "particles_emit" && slot.first != "particles_restart" &&
                       slot.first != "particles_request_process" &&
                       slot.first != "particles_request_process_time");
    expect(replacement && (replacement->lean_hook != nullptr) == lean,
           (label + " keeps its lean descriptor plan").c_str());
  }
}

constexpr const char *kGlobalShaderCalls[] = {
    "global_shader_parameter_add", "global_shader_parameter_remove", "global_shader_parameter_set",
    "global_shader_parameter_set_override"};

void cull_original(void *, Rid, std::uint32_t) {}
void replace_original(void *, Rid, Rid) {}

// Declares the global sampler `name` over the texture `rid`.
void hold_global_texture(grc::rs::Mirror &mirror, const char *name, std::uint64_t rid) {
  using grc::rs::GlobalShaderCall;
  grc::rs::GlobalValue value;
  value.kind = grc::rs::GlobalValue::Kind::Rid;
  value.rid = rid;
  mirror.global_shader_call({GlobalShaderCall::Remove, name, 0, {}});
  mirror.global_shader_call({GlobalShaderCall::Add, name,
                             static_cast<std::int32_t>(grc::rs::GlobalType::Sampler2d), value});
}

void free_original(void *, Rid) {}
void snap_original(void *, Rid, bool) {}

// canvas2d: GRC_VIEWPORTS=off keeps the root view's three setters, and each of the armed, standby
// and lean tables records the call, also while disarmed.
void test_canvas2d_root_hooks() {
  using namespace grc;
  Calibration calib;
  calib.slots = {{"viewport_set_canvas_cull_mask", 1},
                 {"viewport_set_snap_2d_transforms_to_pixel", 2},
                 {"viewport_set_snap_2d_vertices_to_pixel", 3},
                 {"viewport_set_size", 4}};
  for (const char *name : kGlobalShaderCalls) calib.slots.emplace_back(name, calib.slots.size() + 1);
  hooks_set_viewports(false, false);
  HookPlan off;
  hooks_plan(calib, &off);
  expect(off.replacements.empty() && !hooks_canvas2d_planned(),
         "viewports off without canvas2d plans no viewport hook");

  hooks_set_canvas2d(true);
  HookPlan plan;
  hooks_plan(calib, &plan);
  expect(plan.replacements.size() == 7, "canvas2d plans the root view's setters and no other viewport hook");
  rs::Mirror &mirror = rs::mirror_instance();
  mirror.reset();
  mirror.set_root(7, 8, rs2::kIdentityXform);
  for (const auto &slot : plan.replacements) {
    if (slot.index > 3) continue;  // the global shader parameter calls have their own test
    expect(slot.hook && slot.standby && slot.lean_hook, "a root setter is in all three tables");
    if (!slot.hook || !slot.lean_hook) continue;
    // The armed thunk, with the attachment closed, takes the lean path; so does the lean table.
    for (void *thunk : {slot.hook, slot.lean_hook}) {
      mirror.reset();
      mirror.set_root(7, 8, rs2::kIdentityXform);
      if (slot.index == 1) {
        *slot.original_out = reinterpret_cast<void *>(&cull_original);
        const std::uint32_t mask = thunk == slot.hook ? 5 : 6;
        reinterpret_cast<void (*)(void *, Rid, std::uint32_t)>(thunk)(nullptr, {7}, mask);
        expect(mirror.root_view().canvas_cull_mask == mask, "the root's cull mask is recorded");
      } else {
        *slot.original_out = reinterpret_cast<void *>(&snap_original);
        const bool on = thunk == slot.hook;
        reinterpret_cast<void (*)(void *, Rid, bool)>(thunk)(nullptr, {7}, on);
        const rs2::RootView view = mirror.root_view();
        expect((slot.index == 2 ? view.snap_2d_transforms : view.snap_2d_vertices) == on,
               "the root's snap flag is recorded");
      }
    }
  }
  // A lean free drops the freed viewport's records.
  calib.slots = {{"free", 1}};
  HookPlan freeing;
  hooks_plan(calib, &freeing);
  expect(freeing.replacements.size() == 1 && freeing.replacements[0].lean_hook, "free has a lean thunk");
  if (freeing.replacements.size() == 1 && freeing.replacements[0].lean_hook) {
    mirror.reset();
    mirror.set_root(7, 8, rs2::kIdentityXform);
    mirror.note_viewport_cull_mask(7, 5);
    *freeing.replacements[0].original_out = reinterpret_cast<void *>(&free_original);
    reinterpret_cast<void (*)(void *, Rid)>(freeing.replacements[0].lean_hook)(nullptr, {7});
    expect(mirror.root_view().canvas_cull_mask == 0xFFFFFFFFu, "a lean free drops the root's records");
    // A global sampler over a texture that the engine frees stops being known.
    hold_global_texture(mirror, "lean_freed", 9);
    reinterpret_cast<void (*)(void *, Rid)>(freeing.replacements[0].lean_hook)(nullptr, {9});
    expect(!mirror.global_shader_value("lean_freed"), "a lean free reaches the global that held it");
  }
  // So does a lean texture_replace, which frees the by-texture with no free of its own.
  calib.slots = {{"texture_replace", 1}};
  HookPlan replacing;
  hooks_plan(calib, &replacing);
  expect(replacing.replacements.size() == 1 && replacing.replacements[0].lean_hook,
         "texture_replace has a lean thunk");
  if (replacing.replacements.size() == 1 && replacing.replacements[0].lean_hook) {
    hold_global_texture(mirror, "lean_replaced", 11);
    hold_global_texture(mirror, "lean_target", 12);
    *replacing.replacements[0].original_out = reinterpret_cast<void *>(&replace_original);
    reinterpret_cast<void (*)(void *, Rid, Rid)>(replacing.replacements[0].lean_hook)(nullptr, {12},
                                                                                     {11});
    expect(!mirror.global_shader_value("lean_replaced") &&
               mirror.global_shader_value("lean_target").has_value(),
           "a lean replace reaches the global that held the by-texture, and no other");
  }
  hooks_set_canvas2d(false);
  hooks_set_viewports(true, false);
}
// canvas2d: the lean shading thunk calls the engine once and keeps the registry's colour and
// shininess current, which adoption reads at the next arm.
void test_lean_canvas_shading() {
  using namespace grc;
  Calibration calib;
  calib.slots = {{"canvas_texture_set_shading_parameters", 1}};
  hooks_set_canvas2d(true);
  rs::registry_configure(true, rs::RegistryFault::None);
  rs::registry_note_create(300, rs::RegistryKind::CanvasTexture);
  HookPlan plan;
  hooks_plan(calib, &plan);
  expect(plan.replacements.size() == 1 && plan.replacements[0].lean_hook,
         "the shading setter has a lean thunk");
  if (plan.replacements.size() == 1 && plan.replacements[0].lean_hook) {
    *plan.replacements[0].original_out = reinterpret_cast<void *>(&shading_original);
    const float color[4] = {0.5f, 0.25f, 0.125f, 1.0f};
    reinterpret_cast<void (*)(void *, Rid, const float *, float)>(plan.replacements[0].lean_hook)(
        nullptr, {300}, color, 0.25f);
    rs::RegistryCanvasTexture recorded;
    expect(shadings == 1, "the lean shading thunk calls the engine once");
    expect(rs::registry_canvas_texture(300, &recorded) && recorded.shading_set &&
               recorded.base_color == std::array<float, 4>{0.5f, 0.25f, 0.125f, 1.0f} &&
               recorded.shininess == 0.25f,
           "the lean shading thunk records the colour and shininess");
  }
  rs::registry_configure(false, rs::RegistryFault::None);
  hooks_set_canvas2d(false);
}

// A StringName and a Variant as the fake interface below reads them.
struct FakeVariant { GDExtensionVariantType type; double value; };
struct GlobalForwarded {
  int calls = 0;
  const void *name = nullptr;
  const void *value = nullptr;
  std::int32_t type = 0;
  std::uint64_t noted_before = 0;  // the mirror's count when the engine was called
};
GlobalForwarded forwarded;
void global_forwarded(const void *name, std::int32_t type, const void *value) {
  ++forwarded.calls;
  forwarded.name = name;
  forwarded.type = type;
  forwarded.value = value;
  forwarded.noted_before = grc::rs::mirror_instance().global_shader_call_count();
}
void global_add(void *, const void *name, std::int32_t type, const void *value) {
  global_forwarded(name, type, value);
}
void global_remove(void *, const void *name) { global_forwarded(name, 0, nullptr); }
void global_set(void *, const void *name, const void *value) { global_forwarded(name, 0, value); }

// The fake String holds a pointer to the std::string that stands for the StringName.
void fake_string_ctor(GDExtensionUninitializedTypePtr dest, const GDExtensionConstTypePtr *args) {
  *static_cast<const void **>(dest) = args[0];
}
GDExtensionPtrConstructor fake_ptr_constructor(GDExtensionVariantType, int32_t) {
  return &fake_string_ctor;
}
GDExtensionInt fake_utf8(GDExtensionConstStringPtr ptr, char *out, GDExtensionInt size) {
  const auto &text = **static_cast<const std::string *const *>(ptr);
  if (out != nullptr) std::memcpy(out, text.data(), static_cast<std::size_t>(size));
  return static_cast<GDExtensionInt>(text.size());
}
GDExtensionVariantType fake_variant_type(GDExtensionConstVariantPtr ptr) {
  return static_cast<const FakeVariant *>(ptr)->type;
}
void fake_float_from(GDExtensionUninitializedTypePtr dest, GDExtensionVariantPtr ptr) {
  const auto *variant = static_cast<const FakeVariant *>(ptr);
  if (variant->type == GDEXTENSION_VARIANT_TYPE_RID) {
    *static_cast<std::uint64_t *>(dest) = static_cast<std::uint64_t>(variant->value);
    return;
  }
  *static_cast<double *>(dest) = variant->value;
}
GDExtensionTypeFromVariantConstructorFunc fake_from_variant(GDExtensionVariantType) {
  return &fake_float_from;
}
GDExtensionBool fake_booleanize(GDExtensionConstVariantPtr ptr) {
  return static_cast<const FakeVariant *>(ptr)->value != 0.0;
}

// canvas2d is granted only when every hook that reports what it states is there: without one of
// them the capture would send the engine's default for a value whose setter it never saw.
void test_canvas2d_grant_hooks() {
  using namespace grc;
  std::vector<const char *> needed = {"viewport_set_canvas_cull_mask",
                                      "viewport_set_snap_2d_transforms_to_pixel",
                                      "viewport_set_snap_2d_vertices_to_pixel",
                                      "canvas_texture_create",
                                      "canvas_texture_set_channel",
                                      "canvas_texture_set_shading_parameters",
                                      "canvas_texture_set_texture_filter",
                                      "canvas_texture_set_texture_repeat"};
  needed.insert(needed.end(), std::begin(kGlobalShaderCalls), std::end(kGlobalShaderCalls));
  const auto planned_without = [&](const char *missing) {
    Calibration calib;
    for (const char *name : needed) {
      if (missing == nullptr || std::strcmp(name, missing) != 0) {
        calib.slots.emplace_back(name, calib.slots.size() + 1);
      }
    }
    HookPlan plan;
    hooks_plan(calib, &plan);
    return hooks_canvas2d_planned();
  };
  hooks_set_canvas2d(true);
  expect(planned_without(nullptr), "a record with every hook grants canvas2d");
  for (const char *name : needed) {
    const std::string what = std::string("a record without ") + name + " cannot grant canvas2d";
    expect(!planned_without(name), what.c_str());
  }
  hooks_set_canvas2d(false);
}

// canvas2d: the global shader parameter hooks are planned only with the switch, and the armed
// thunk, its closed-attachment path and the lean table each record the call after forwarding it.
void test_canvas2d_global_hooks() {
  using namespace grc;
  Calibration calib;
  for (const char *name : kGlobalShaderCalls) calib.slots.emplace_back(name, calib.slots.size() + 1);
  const auto listed = [](const std::vector<std::string> &names, const char *name) {
    return std::find(names.begin(), names.end(), name) != names.end();
  };

  for (const Calibration &record : {calib, Calibration()}) {
    HookPlan off;
    hooks_plan(record, &off);
    expect(off.replacements.empty(), "without canvas2d no global shader hook is installed");
    for (const char *name : kGlobalShaderCalls) {
      expect(!listed(off.planned, name) && !listed(off.omitted, name),
             "without canvas2d the global shader hooks are neither planned nor omitted");
      expect(hooks_method_counts().count(name) == 0, "and counters.json does not name them");
    }
  }

  hooks_set_viewports(false, false);
  hooks_set_canvas2d(true);
  Calibration older;
  older.slots = {{"viewport_set_canvas_cull_mask", 5},
                 {"viewport_set_snap_2d_transforms_to_pixel", 6},
                 {"viewport_set_snap_2d_vertices_to_pixel", 7}};
  HookPlan lacking;
  hooks_plan(older, &lacking);
  expect(!hooks_canvas2d_planned(), "a record without the global calls cannot grant canvas2d");
  for (const char *name : kGlobalShaderCalls) {
    expect(listed(lacking.omitted, name), "and the plan names what the record lacks");
    expect(lacking.missing_required != name, "which is not a required hook");
  }

  HookPlan plan;
  hooks_plan(calib, &plan);
  expect(plan.replacements.size() == 4, "canvas2d plans the four global shader calls");
  if (plan.replacements.size() != 4) {
    hooks_set_canvas2d(false);
    return;
  }

  const Iface saved = g_iface;
  g_iface.variant_get_ptr_constructor = &fake_ptr_constructor;
  g_iface.variant_get_ptr_destructor = nullptr;
  g_iface.string_to_utf8_chars = &fake_utf8;
  g_iface.variant_get_type = &fake_variant_type;
  g_iface.get_variant_to_type_constructor = &fake_from_variant;
  g_iface.variant_booleanize = &fake_booleanize;
  rs::Mirror &mirror = rs::mirror_instance();
  for (const auto &slot : plan.replacements) {
    expect(slot.hook && slot.standby && slot.lean_hook, "a global call is in all three tables");
  }
  // 0: the armed thunk with the attachment open; 1: with it closed; 2: the lean table. Each takes a
  // name of its own through remove, add, set and override, and the table of globals shows each.
  const char *names[3] = {"wind_open", "wind_closed", "wind_lean"};
  for (int table = 0; table < 3; ++table) {
    if (table == 0) {
      hooks_attachment_open();
    }
    const std::string name = names[table];
    for (const int index : {2, 1, 3, 4}) {
      const FakeVariant value{GDEXTENSION_VARIANT_TYPE_FLOAT, 0.125 * index};
      for (const auto &slot : plan.replacements) {
        if (slot.index != static_cast<std::size_t>(index)) continue;
        void *thunk = table == 2 ? slot.lean_hook : slot.hook;
        const std::uint64_t before = mirror.global_shader_call_count();
        forwarded = GlobalForwarded();
        if (index == 1) {
          *slot.original_out = reinterpret_cast<void *>(&global_add);
          reinterpret_cast<void (*)(void *, const void *, std::int32_t, const void *)>(thunk)(
              nullptr, &name, static_cast<std::int32_t>(rs::GlobalType::Float), &value);
        } else if (index == 2) {
          *slot.original_out = reinterpret_cast<void *>(&global_remove);
          reinterpret_cast<void (*)(void *, const void *)>(thunk)(nullptr, &name);
        } else {
          *slot.original_out = reinterpret_cast<void *>(&global_set);
          reinterpret_cast<void (*)(void *, const void *, const void *)>(thunk)(nullptr, &name,
                                                                                &value);
        }
        const bool removes = index == 2;
        expect(forwarded.calls == 1 && forwarded.name == &name &&
                   forwarded.value == (removes ? nullptr : &value) &&
                   forwarded.type ==
                       (index == 1 ? static_cast<std::int32_t>(rs::GlobalType::Float) : 0) &&
                   forwarded.noted_before == before,
               "the engine gets the call once, unchanged, before it is recorded");
        const auto seen = mirror.global_shader_value(name);
        expect(mirror.global_shader_call_count() == before + 1 &&
                   (removes ? !seen
                            : seen && seen->type == rs2::VariantType::Float &&
                                  seen->floats == std::vector<double>{0.125 * index}),
               "the call reaches the table with its name, declared type and value");
      }
    }
    if (table == 0) {
      hooks_attachment_close();
    }
  }
  const std::uint64_t kept = mirror.global_shader_call_count();
  mirror.reset();
  expect(mirror.global_shader_call_count() == kept &&
             mirror.global_shader_value("wind_lean").has_value(),
         "a mirror reset keeps the globals");
  g_iface = saved;
  hooks_set_canvas2d(false);
}

// canvas2d: the armed global hook adopts the texture that its call leaves a sampler showing, while
// adoption runs.
// canvas2d: the proof of a global's texture goes when the engine frees the texture, by each of the
// four hooks that hear of it, with no stream.
void test_canvas2d_global_proof_free() {
  using namespace grc;
  // A GL host: only a texture's class proves it 2D, so only there is a proof kept.
  rs::adopt_resources_begin(rs::AdoptFault::None, /*dummy_host=*/false);
  rs::adopt_resources_end();
  fake::World &world = fake::world();
  const std::size_t before = rs::global_texture_proof_count();
  for (const std::uint64_t rid : {0xabf001, 0xabf002, 0xabf003, 0xabf004}) {
    auto &texture = world.make({"Object", "Resource", "Texture", "ImageTexture", "Texture2D"}, rid);
    rs::prove_global_texture(&texture, rid);
  }
  expect(rs::global_texture_proof_count() == before + 4, "a 2D resource proves its texture");
  Calibration calib;
  calib.slots = {{"free", 1}, {"texture_replace", 2}};
  hooks_set_viewports(false, false);
  hooks_set_canvas2d(true);
  HookPlan plan;
  hooks_plan(calib, &plan);
  hooks_attachment_open();
  for (const auto &slot : plan.replacements) {
    if (slot.lean_hook == nullptr) continue;
    const bool freeing = slot.index == 1;
    *slot.original_out = freeing ? reinterpret_cast<void *>(&free_original)
                                 : reinterpret_cast<void *>(&replace_original);
    for (const bool lean : {true, false}) {
      void *hook = lean ? slot.lean_hook : slot.hook;
      const std::uint64_t rid = (freeing ? 0xabf001 : 0xabf003) + (lean ? 0 : 1);
      const std::size_t held = rs::global_texture_proof_count();
      if (freeing) {
        reinterpret_cast<void (*)(void *, Rid)>(hook)(nullptr, {rid});
      } else {
        reinterpret_cast<void (*)(void *, Rid, Rid)>(hook)(nullptr, {77}, {rid});
      }
      const std::string what = std::string(lean ? "a lean " : "a ") +
                               (freeing ? "free" : "texture_replace") + " drops the proof";
      expect(rs::global_texture_proof_count() == held - 1, what.c_str());
    }
  }
  expect(rs::global_texture_proof_count() == before, "no proof outlives its texture");
  hooks_attachment_close();
  hooks_set_canvas2d(false);
}

void test_canvas2d_global_texture_hook() {
  using namespace grc;
  Calibration calib;
  for (const char *name : kGlobalShaderCalls) calib.slots.emplace_back(name, calib.slots.size() + 1);
  hooks_set_viewports(false, false);
  hooks_set_canvas2d(true);
  HookPlan plan;
  hooks_plan(calib, &plan);
  // Adoption looks up its engine methods once and keeps them, as at arm. It needs the whole fake
  // engine, so this comes before the hook's own decoding fakes replace parts of it.
  std::string missing;
  expect(rs::adopt_binds_ready(&missing), "adoption finds its engine methods");
  const Iface saved = g_iface;
  g_iface.variant_get_ptr_constructor = &fake_ptr_constructor;
  g_iface.variant_get_ptr_destructor = nullptr;
  g_iface.string_to_utf8_chars = &fake_utf8;
  g_iface.variant_get_type = &fake_variant_type;
  g_iface.get_variant_to_type_constructor = &fake_from_variant;
  g_iface.variant_booleanize = &fake_booleanize;
  // Adoption reads a cold texture back from the server: the reads are what it was asked to adopt.
  std::vector<std::uint64_t> reads;
  fake::World &world = fake::world();
  world.singletons["RenderingServer"] = &world.make({"Object", "RenderingServer"});
  world.overrides["RenderingServer.texture_2d_get"] =
      [&reads](fake::Object *, const GDExtensionConstTypePtr *args, void *) {
        reads.push_back(fake::arg_u64(args, 0));
      };
  rs::Mirror &mirror = rs::mirror_instance();
  mirror.set_canvas2d(true);
  mirror.reset();
  mirror.set_root(7, 8, rs2::kIdentityXform);
  rs::mirror_enable(true);
  rs::resource_log().start(0, 0, false);
  // As on a headless host: a GL host refuses a texture it cannot prove to be 2D, which is not what
  // this is about, and this fake has no renderer to say otherwise.
  rs::adopt_resources_begin(rs::AdoptFault::None, /*dummy_host=*/true);
  hooks_attachment_open();
  const auto call = [&plan](std::size_t index, const std::string &name, std::int32_t type,
                            const FakeVariant &value) {
    for (const auto &slot : plan.replacements) {
      if (slot.index != index) continue;
      if (index == 1) {
        *slot.original_out = reinterpret_cast<void *>(&global_add);
        reinterpret_cast<void (*)(void *, const void *, std::int32_t, const void *)>(slot.hook)(
            nullptr, &name, type, &value);
      } else {
        *slot.original_out = reinterpret_cast<void *>(&global_set);
        reinterpret_cast<void (*)(void *, const void *, const void *)>(slot.hook)(nullptr, &name,
                                                                                &value);
      }
    }
  };
  const auto texture = [](std::uint64_t rid) {
    return FakeVariant{GDEXTENSION_VARIANT_TYPE_RID, static_cast<double>(rid)};
  };
  const auto sampler = static_cast<std::int32_t>(rs::GlobalType::Sampler2d);
  const std::string added = "hook_added", cleared = "hook_cleared", number = "hook_number";
  mirror.global_shader_call({rs::GlobalShaderCall::Remove, added, 0, {}});
  call(1, added, sampler, texture(0xabe001));
  expect(reads == std::vector<std::uint64_t>{0xabe001}, "an added sampler's texture is adopted");
  call(3, added, 0, texture(0xabe002));
  expect(reads.size() == 2 && reads.back() == 0xabe002, "so is the one a set gives it");
  mirror.global_shader_call({rs::GlobalShaderCall::Remove, number, 0, {}});
  call(1, number, static_cast<std::int32_t>(rs::GlobalType::Float),
       FakeVariant{GDEXTENSION_VARIANT_TYPE_FLOAT, 2.0});
  expect(reads.size() == 2, "a number names no texture");
  // Clearing an override shows the value under it, which the call does not carry.
  hold_global_texture(mirror, cleared.c_str(), 0xabe003);
  call(4, cleared, 0, FakeVariant{GDEXTENSION_VARIANT_TYPE_NIL, 0.0});
  expect(reads.size() == 3 && reads.back() == 0xabe003,
         "a cleared override adopts the value under it");
  hooks_attachment_close();
  rs::adopt_resources_end();
  for (const std::uint64_t rid : {0xabe001, 0xabe002, 0xabe003}) mirror.forget_freed_rid(rid);
  rs::resource_log().stop();
  rs::mirror_enable(false);
  mirror.set_canvas2d(false);
  world.overrides.erase("RenderingServer.texture_2d_get");
  g_iface = saved;
  hooks_set_canvas2d(false);
  hooks_set_viewports(true, false);
}

// canvas2d: the lean table runs with no OffmainGuard, so nothing counts it against a disarm. Its
// thunks record only in state that lives from load to exit: no hook log, no adoption.
void test_canvas2d_lean_state() {
  using namespace grc;
  Calibration calib;
  calib.slots = {{"viewport_set_canvas_cull_mask", 1},
                 {"viewport_set_snap_2d_transforms_to_pixel", 2},
                 {"viewport_set_snap_2d_vertices_to_pixel", 3},
                 {"free", 4},
                 {"texture_replace", 5}};
  for (const char *name : kGlobalShaderCalls) calib.slots.emplace_back(name, calib.slots.size() + 1);
  hooks_set_viewports(false, false);
  hooks_set_canvas2d(true);
  HookPlan plan;
  hooks_plan(calib, &plan);
  const Iface saved = g_iface;
  g_iface.variant_get_ptr_constructor = &fake_ptr_constructor;
  g_iface.variant_get_ptr_destructor = nullptr;
  g_iface.string_to_utf8_chars = &fake_utf8;
  g_iface.variant_get_type = &fake_variant_type;
  g_iface.get_variant_to_type_constructor = &fake_from_variant;
  g_iface.variant_booleanize = &fake_booleanize;
  std::vector<std::uint64_t> reads;
  fake::World &world = fake::world();
  world.overrides["RenderingServer.texture_2d_get"] =
      [&reads](fake::Object *, const GDExtensionConstTypePtr *args, void *) {
        reads.push_back(fake::arg_u64(args, 0));
      };
  rs::Mirror &mirror = rs::mirror_instance();
  mirror.set_canvas2d(true);
  rs::mirror_enable(true);  // resets the mirror, so the root comes after
  mirror.set_root(7, 8, rs2::kIdentityXform);
  const std::string name = "lean_sampler";
  mirror.global_shader_call({rs::GlobalShaderCall::Remove, name, 0, {}});
  rs::resource_log().start(0, 0, true);
  rs::adopt_resources_begin(rs::AdoptFault::None, /*dummy_host=*/true);
  hooks_set_main_thread();
  hooks_set_test_inflight_delay_ms(1, false, true);
  rs::resource_log().take_lines();
  const std::uint64_t uncounted = hooks_test_uncounted_accesses();
  const FakeVariant sampled{GDEXTENSION_VARIANT_TYPE_RID, static_cast<double>(0xabe101)};
  std::thread([&] {
    for (const std::size_t index : {1u, 2u, 3u, 6u, 8u, 9u, 5u, 4u}) {
      for (const auto &slot : plan.replacements) {
        if (slot.index != index || slot.lean_hook == nullptr) continue;
        void *hook = slot.lean_hook;
        void *&original = *slot.original_out;
        if (index == 1) {
          original = reinterpret_cast<void *>(&cull_original);
          reinterpret_cast<void (*)(void *, Rid, std::uint32_t)>(hook)(nullptr, {7}, 5);
        } else if (index <= 3) {
          original = reinterpret_cast<void *>(&snap_original);
          reinterpret_cast<void (*)(void *, Rid, bool)>(hook)(nullptr, {7}, true);
        } else if (index == 4) {
          original = reinterpret_cast<void *>(&free_original);
          reinterpret_cast<void (*)(void *, Rid)>(hook)(nullptr, {0xabe102});
        } else if (index == 5) {
          original = reinterpret_cast<void *>(&replace_original);
          reinterpret_cast<void (*)(void *, Rid, Rid)>(hook)(nullptr, {77}, {0xabe103});
        } else if (index == 6) {
          original = reinterpret_cast<void *>(&global_add);
          reinterpret_cast<void (*)(void *, const void *, std::int32_t, const void *)>(hook)(
              nullptr, &name, static_cast<std::int32_t>(rs::GlobalType::Sampler2d), &sampled);
        } else {
          original = reinterpret_cast<void *>(&global_set);
          reinterpret_cast<void (*)(void *, const void *, const void *)>(hook)(nullptr, &name,
                                                                              &sampled);
        }
      }
    }
  }).join();
  expect(hooks_test_uncounted_accesses() == uncounted,
         "a lean thunk reaches nothing of an arm off the main thread");
#if SCENEWIRE_DEV_PATHS
  expect(rs::resource_log().take_lines().empty(), "a lean thunk writes no hook log line");
#endif
  expect(reads.empty(), "a lean global call adopts nothing");
  const auto seen = mirror.global_shader_value(name);
  expect(seen && seen->tex_rid == 0xabe101, "a lean global call is still recorded");
  const rs2::RootView view = mirror.root_view();
  expect(view.canvas_cull_mask == 5 && view.snap_2d_transforms && view.snap_2d_vertices,
         "and so are the lean root setters");
  hooks_set_test_inflight_delay_ms(0);
  rs::adopt_resources_end();
  rs::resource_log().stop();
  rs::mirror_enable(false);
  mirror.set_canvas2d(false);
  world.overrides.erase("RenderingServer.texture_2d_get");
  g_iface = saved;
  hooks_set_canvas2d(false);
  hooks_set_viewports(true, false);
}

// The hooks' fake engine for the shader and material calls: each create names the next RID.
std::uint64_t next_rid = 0;
Rid rid_from_code(void *, const void *, const void *) { return {next_rid}; }
Rid rid_create(void *) { return {next_rid}; }
void code_original(void *, Rid, const void *) {}
void material_shader_original(void *, Rid, Rid) {}

// canvas2d: a global that lifts or refuses a shader moves the resource log as it moves the mirror:
// the shader's status, reason and version, and the versions of the materials that use it.
void test_canvas2d_global_shader_log() {
  using namespace grc;
  using rs::GlobalShaderCall;
  Calibration calib;
  calib.slots = {{"shader_create_from_code", 0}, {"shader_set_code", 1}, {"material_create", 2},
                 {"material_set_shader", 3}, {"free", 4}};
  HookPlan plan;
  hooks_plan(calib, &plan);
  void *table[] = {nullptr, nullptr, reinterpret_cast<void *>(&rid_from_code),
                   reinterpret_cast<void *>(&code_original), reinterpret_cast<void *>(&rid_create),
                   reinterpret_cast<void *>(&material_shader_original),
                   reinterpret_cast<void *>(&free_original)};
  struct Server { void **vptr; } server{table + 2};
  ShadowVtable shadow;
  std::string error;
  expect(shadow.build(&server, 5, plan.replacements, &error), "global shader log: vtable builds");
  expect(shadow.publish(ShadowVtable::Table::Armed), "global shader log: vtable arms");
  hooks_attachment_open();

  rs::Mirror &mirror = rs::mirror_instance();
  rs::ResourceLog &log = rs::resource_log();
  const auto session = [&] {
    mirror.set_canvas2d(true);
    mirror.reset();
    mirror.set_root(7, 8, rs2::kIdentityXform);
    rs::mirror_enable(true);
    log.set_canvas2d(true);
    log.start(0, 0, true);
  };
  const std::string wind =
      "shader_type canvas_item;\nglobal uniform float wind;\nvoid fragment() { COLOR.a = wind; }\n";
  const std::string windier = wind + "// again\n";
  const auto create_shader = [&](std::uint64_t rid) {
    next_rid = rid;
    reinterpret_cast<Rid (*)(void *, const void *, const void *)>(server.vptr[0])(&server, &wind,
                                                                                nullptr);
  };
  const auto set_code = [&](std::uint64_t rid, const std::string &code) {
    reinterpret_cast<void (*)(void *, Rid, const void *)>(server.vptr[1])(&server, {rid}, &code);
  };
  const auto create_material = [&](std::uint64_t rid, std::uint64_t shader) {
    next_rid = rid;
    reinterpret_cast<Rid (*)(void *)>(server.vptr[2])(&server);
    reinterpret_cast<void (*)(void *, Rid, Rid)>(server.vptr[3])(&server, {rid}, {shader});
  };
  const auto declare = [&](bool known) {
    mirror.global_shader_call({GlobalShaderCall::Remove, "wind", 0, {}});
    if (!known) return;
    rs::GlobalValue value;
    value.kind = rs::GlobalValue::Kind::Float;
    value.d = 1.0;
    mirror.global_shader_call({GlobalShaderCall::Add, "wind",
                               static_cast<std::int32_t>(rs::GlobalType::Float), value});
  };
  // The frame callback's two judging calls, each followed by the drain.
  const auto service = [&] {
    mirror.service_globals();
    hooks_log_global_verdicts();
  };
  std::uint64_t seq = 0;
  const auto snapshot = [&] {
    ++seq;
    auto state = mirror.snapshot(seq, seq).state;
    hooks_log_global_verdicts();
    return state;
  };
  // Shader 1 and every material: the log's entries against the mirror's.
  const auto agree = [&](bool ok, std::uint64_t shader_rid, const char *what) {
    const auto state = snapshot();
    const auto *entry = rs::ResourceLogTestAccess::shader(log, shader_rid);
    bool found = false;
    for (const auto &shader : state.shaders) {
      found = true;
      expect(entry != nullptr && entry->version == shader.version &&
                 (entry->status == "ok") == (shader.status == rs2::ShaderStatus::Ok) &&
                 (shader.status == rs2::ShaderStatus::Ok) == ok &&
                 entry->reason == (ok ? "" : "shader-global-uniform"),
             what);
    }
    expect(found, what);
    for (const auto &material : state.materials) {
      // The materials are RIDs 0x701.. in the order of their ids.
      expect(rs::ResourceLogTestAccess::material_version(log, 0x700 + material.id) ==
                 material.version,
             what);
    }
  };
  // The log's lines for re-judged shaders since the last call.
  [[maybe_unused]] const auto rejudged_lines = [&] {
    const std::string text = log.take_lines();
    std::size_t count = 0;
    for (std::size_t at = text.find("\"shader_rejudged\""); at != std::string::npos;
         at = text.find("\"shader_rejudged\"", at + 1)) {
      ++count;
    }
    return count;
  };

  session();
  declare(false);
  service();
  create_shader(0x801);
  create_material(0x701, 0x801);
  agree(false, 0x801, "a shader reading an unknown global is refused in both");
  log.take_lines();

  declare(true);
  service();
#if SCENEWIRE_DEV_PATHS
  expect(rejudged_lines() == 1, "a lift is one line, taken after service_globals()");
#endif
  agree(true, 0x801, "a global that lifts a shader lifts it in the log, with its material");
#if SCENEWIRE_DEV_PATHS
  expect(rejudged_lines() == 0, "each change is taken once");
#endif
  create_material(0x702, 0x801);
  agree(true, 0x801, "a new material on a lifted shader");
  set_code(0x801, windier);
  agree(true, 0x801, "a lifted shader's new code is lifted in the log too");

  log.take_lines();
  declare(false);
  agree(false, 0x801, "a refusal that the snapshot judged reaches the log");
#if SCENEWIRE_DEV_PATHS
  expect(rejudged_lines() == 1, "once, whichever call ran first");
#endif
  set_code(0x801, wind);
  agree(false, 0x801, "a refused shader's new code stays refused in both");

  // Judged, and not taken before the shader goes: the materials still count both changes.
  declare(true);
  mirror.service_globals();
  reinterpret_cast<void (*)(void *, Rid)>(server.vptr[4])(&server, {0x801});
  hooks_log_global_verdicts();
  const auto freed = snapshot();
  expect(freed.materials.size() == 2, "both materials stay");
  for (const auto &material : freed.materials) {
    expect(rs::ResourceLogTestAccess::material_version(log, 0x700 + material.id) == material.version,
           "a shader freed before its verdict is taken leaves the material versions equal");
  }

  // Judged, and not taken before the next stream, which sees the same shader and material again.
  create_shader(0x802);
  create_material(0x703, 0x802);
  declare(false);
  mirror.service_globals();
  log.stop();
  session();
  create_shader(0x802);
  create_material(0x703, 0x802);
  log.take_lines();
  hooks_log_global_verdicts();
  expect(log.take_lines().empty() &&
             rs::ResourceLogTestAccess::material_version(log, 0x703) == 2,
         "a stream's verdicts do not reach the next one");
  // The next stream judges a shader against the published table before it publishes again.
  declare(true);
  service();
  log.stop();
  session();
  create_shader(0x803);
  agree(true, 0x803, "a shader of the next stream agrees from its first entry");
  declare(false);
  service();
  agree(false, 0x803, "and after a change there");

  // A sampler global is known only while its texture is in the stream's table: the next stream,
  // which has not met the texture, judges its first shader without the last stream's answer.
  mirror.texture_2d_placeholder_create(0xabf100, 1);
  rs::GlobalValue map;
  map.kind = rs::GlobalValue::Kind::Rid;
  map.rid = 0xabf100;
  mirror.global_shader_call({GlobalShaderCall::Remove, "tint_map", 0, {}});
  mirror.global_shader_call({GlobalShaderCall::Add, "tint_map",
                             static_cast<std::int32_t>(rs::GlobalType::Sampler2d), map});
  const std::string mapped =
      "shader_type canvas_item;\nglobal uniform sampler2D tint_map;\n"
      "void fragment() { COLOR = texture(tint_map, UV); }\n";
  snapshot();
  service();
  log.stop();
  session();
  log.take_lines();
  next_rid = 0x804;
  reinterpret_cast<Rid (*)(void *, const void *, const void *)>(server.vptr[0])(&server, &mapped,
                                                                              nullptr);
  const auto *first_entry = rs::ResourceLogTestAccess::shader(log, 0x804);
  expect(first_entry != nullptr && first_entry->version == 1 && first_entry->status == "unsupported" &&
             first_entry->reason == "shader-global-uniform",
         "the last stream's sampler does not lift a shader of the next one");
  service();
#if SCENEWIRE_DEV_PATHS
  expect(rejudged_lines() == 0, "and no verdict has to take it back");
#endif
  const auto unmapped = snapshot();
  std::size_t judged = 0;
  for (const auto &shader : unmapped.shaders) {
    ++judged;
    expect(shader.version == 1 && shader.status == rs2::ShaderStatus::Unsupported,
           "the mirror refuses it from its first version");
  }
  expect(judged == 1, "the next stream has the one shader");

  log.stop();
  rs::mirror_enable(false);
  mirror.set_canvas2d(false);
  log.set_canvas2d(false);
  bool was_shadow = false, restored = false;
  expect(shadow.disarm(&was_shadow, &restored) && was_shadow && restored,
         "global shader log: vtable restores engine");
  hooks_attachment_close();
}

}  // namespace

int main() {
  using namespace grc;
  using namespace grc::rs;
  fake::install();
  g_iface.string_to_utf8_chars = &shader_utf8;
  registry_configure(true, RegistryFault::None);
  test_internal_shader(false);
  test_internal_shader(true);
  test_shader_text_replaced_mid_hook();
  registry_configure(false, RegistryFault::None);
  test_canvas2d_global_shader_log();
  test_late_version_plans();
  test_canvas2d_root_hooks();
  test_canvas2d_grant_hooks();
  test_lean_canvas_shading();
  test_canvas2d_global_hooks();
  test_canvas2d_global_proof_free();
  test_canvas2d_global_texture_hook();
  test_canvas2d_lean_state();
#ifdef _WIN32
  _putenv_s("GRC_STREAM_VERSION", "24");
#else
  setenv("GRC_STREAM_VERSION", "24", 1);
#endif
  Calibration calib;
  calib.slots = {{"texture_proxy_create", 1}, {"texture_proxy_update", 2},
                 {"texture_set_size_override", 3}, {"texture_replace", 4}, {"free", 5}};
  hooks_set_viewports(true, false);
  HookPlan plan;
  // This deliberately partial calibration only plans these descriptor slots; required unrelated slots
  // are absent. No shadow table is installed and no unrelated original is ever called.
  hooks_plan(calib, &plan);
  void *create_thunk = nullptr, *update_thunk = nullptr;
  void *size_thunk = nullptr, *replace_thunk = nullptr, *free_thunk = nullptr;
  for (const auto &slot : plan.replacements) {
    if (slot.index == 1) {
      create_thunk = slot.lean_hook;
      *slot.original_out = reinterpret_cast<void *>(&create);
    } else if (slot.index == 2) {
      update_thunk = slot.lean_hook;
      *slot.original_out = reinterpret_cast<void *>(&update);
    } else if (slot.index == 3) {
      size_thunk = slot.lean_hook;
      *slot.original_out = reinterpret_cast<void *>(&size);
    } else if (slot.index == 4) {
      replace_thunk = slot.lean_hook;
      *slot.original_out = reinterpret_cast<void *>(&replace);
    } else if (slot.index == 5) {
      free_thunk = slot.lean_hook;
      *slot.original_out = reinterpret_cast<void *>(&free_rid);
    }
  }
  expect(create_thunk && update_thunk, "proxy create/update have lean thunks");
  expect(size_thunk && replace_thunk && free_thunk, "size override/replace/free have lean thunks");
  if (!create_thunk || !update_thunk || !size_thunk || !replace_thunk || !free_thunk) return 1;
  registry_configure(true, RegistryFault::None);
  registry_set_viewports(true);
  mirror_enable(false);
  hooks_attachment_close();
  const auto proxy = reinterpret_cast<Rid (*)(void *, Rid)>(create_thunk)(nullptr, {201});
  reinterpret_cast<void (*)(void *, Rid, Rid)>(update_thunk)(nullptr, proxy, {202});
  RegistryProxy p;
  expect(creates == 1 && updates == 1, "each lean thunk forwards once");
  expect(registry_proxy(proxy.id, &p) && p.base == 202, "lean update records latest base");
  for (int cycle = 0; cycle < 3; ++cycle) {
    registry_configure(true, RegistryFault::None, kRegistryDefaultCap, true);
    expect(registry_viewports(), "lean configure keeps viewport tracking enabled");
    expect(registry_proxy(proxy.id, &p) && p.base == std::uint64_t(202 + cycle),
           "lean configure preserves proxy identity and descriptor");
    reinterpret_cast<void (*)(void *, Rid, Rid)>(update_thunk)(nullptr, proxy, {std::uint64_t(203 + cycle)});
    expect(registry_proxy(proxy.id, &p) && p.base == std::uint64_t(203 + cycle),
           "lean updates still work after configure");
    expect(!mirror_enabled(), "lean proxy calls do not start a mirror");
  }
  registry_note_proxy_create(102, 0, 301);
  registry_configure(true, RegistryFault::None, kRegistryDefaultCap, true);
  expect(registry_proxy(102, &p) && p.base == 0 && p.viewport == 301,
         "lean configure preserves an existing viewport association");
  reinterpret_cast<void (*)(void *, Rid, int, int)>(size_thunk)(nullptr, {401}, 13, 11);
  std::uint32_t width = 0, height = 0;
  expect(registry_texture_size_override(401, &width, &height) && width == 13 && height == 11 &&
             !registry_lookup(401, nullptr), "lean size thunk records without a texture entry");
  reinterpret_cast<void (*)(void *, Rid, Rid)>(replace_thunk)(nullptr, {402}, {401});
  expect(registry_texture_size_override(402, &width, &height) && width == 13 && height == 11 &&
             !registry_texture_size_override(401, &width, &height), "lean replace thunk moves logical size");
  reinterpret_cast<void (*)(void *, Rid, Rid)>(replace_thunk)(nullptr, {402}, {403});
  expect(!registry_texture_size_override(402, &width, &height), "lean replace thunk clears logical size");
  reinterpret_cast<void (*)(void *, Rid, int, int)>(size_thunk)(nullptr, {402}, 17, 19);
  reinterpret_cast<void (*)(void *, Rid)>(free_thunk)(nullptr, {402});
  expect(!registry_texture_size_override(402, &width, &height), "lean free thunk drops logical size");
  expect(sizes == 2 && replaces == 2 && frees == 1 && !mirror_enabled(),
         "lean descriptor thunks forward once without starting a mirror");
  registry_note_free(proxy.id);
  registry_note_free(102);
  expect(registry_stats().entries == 0, "free retires retained proxies");
  registry_configure(false, RegistryFault::None);
  std::printf("rs_lean_proxy_test: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
