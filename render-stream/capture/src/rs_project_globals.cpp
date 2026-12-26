#include "rs_project_globals.h"

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "iface.h"
#include "rs_adopt.h"
#include "rs_globals.h"
#include "rs_mirror.h"
#include "rs_root_query.h"
#include "rs_variant.h"

namespace grc {
namespace rs {

namespace {

// Method hashes from `godot --dump-extension-api` of Godot 4.5.1 (as rs_adopt.cpp).
constexpr std::int64_t kObjectGetPropertyList = 3995934104LL;    // () -> Array[Dictionary]
constexpr std::int64_t kGetSettingWithOverride = 2760726917LL;  // (StringName) -> Variant
constexpr std::int64_t kLoaderHasCached = 2323990056LL;          // (String) -> bool
constexpr std::int64_t kLoaderGetCachedRef = 1748875256LL;       // (String) -> Resource

void log_line(const std::string &text) {
  std::fprintf(stdout, "[grc] globals: %s\n", text.c_str());
  std::fflush(stdout);
}

bool g_decided = false;  // the statement is about the load, so a later arm does not repeat it
// The stated samplers whose resource was not loaded at the statement.
std::vector<ProjectSampler> g_unresolved;

// A Variant the engine writes into (24 bytes of 40, all zero is NIL), destroyed with the scope.
struct OwnedVariant {
  alignas(8) unsigned char bytes[40] = {};
  OwnedVariant() = default;
  OwnedVariant(const OwnedVariant &) = delete;
  OwnedVariant &operator=(const OwnedVariant &) = delete;
  ~OwnedVariant() { g_iface.variant_destroy(bytes); }
};

struct OwnedText {  // a String
  alignas(8) unsigned char bytes[8] = {};
  OwnedText() = default;
  explicit OwnedText(const std::string &text) {
    g_iface.string_new_with_utf8_chars(bytes, text.c_str());
  }
  OwnedText(const OwnedText &) = delete;
  OwnedText &operator=(const OwnedText &) = delete;
  ~OwnedText() {
    const GDExtensionPtrDestructor destroy =
        g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING);
    if (destroy != nullptr) destroy(bytes);
  }
};

bool engine_can_be_asked() {
  return g_iface.object_method_bind_call != nullptr &&
         g_iface.object_method_bind_ptrcall != nullptr && g_iface.variant_call != nullptr &&
         g_iface.variant_get_type != nullptr && g_iface.variant_get_indexed != nullptr &&
         g_iface.variant_get_named != nullptr && g_iface.variant_stringify != nullptr &&
         g_iface.variant_destroy != nullptr && g_iface.string_new_with_utf8_chars != nullptr &&
         g_iface.variant_get_ptr_destructor != nullptr &&
         g_iface.get_variant_from_type_constructor != nullptr &&
         g_iface.ref_get_object != nullptr && g_iface.ref_set_object != nullptr;
}

// GDScript's `String(value)`.
std::string stringify(const void *variant) {
  OwnedText text;
  g_iface.variant_stringify(variant, text.bytes);
  return decode_string(text.bytes);
}

// `dictionary[key]`; false when it has no such key.
bool read_key(const void *dictionary, const char *key, OwnedVariant *out) {
  StringName name(key);
  GDExtensionBool valid = 0;
  g_iface.variant_get_named(dictionary, name.ptr(), out->bytes, &valid);
  return valid != 0;
}

// Every `shader_globals/` setting, in the order of the property list, which is the order the
// engine's loader takes them in. False when the engine cannot be asked.
bool read_settings(std::vector<ProjectGlobalSetting> *out) {
  if (!engine_can_be_asked()) return false;
  void *settings = singleton_object("ProjectSettings");
  const auto list_bind = method_bind("Object", "get_property_list", kObjectGetPropertyList);
  const auto value_bind =
      method_bind("ProjectSettings", "get_setting_with_override", kGetSettingWithOverride);
  if (settings == nullptr || list_bind == nullptr || value_bind == nullptr) return false;
  OwnedVariant list;
  GDExtensionCallError error{};
  g_iface.object_method_bind_call(list_bind, settings, nullptr, 0, list.bytes, &error);
  if (error.error != GDEXTENSION_CALL_OK) return false;
  OwnedVariant size;
  StringName size_method("size");
  g_iface.variant_call(list.bytes, size_method.ptr(), nullptr, 0, size.bytes, &error);
  if (error.error != GDEXTENSION_CALL_OK) return false;
  const GlobalValue count = read_global_value(size.bytes);
  if (count.kind != GlobalValue::Kind::Int) return false;
  for (std::int64_t i = 0; i < count.i; ++i) {
    OwnedVariant entry, name_value;
    GDExtensionBool valid = 0;
    GDExtensionBool out_of_bounds = 0;
    g_iface.variant_get_indexed(list.bytes, i, entry.bytes, &valid, &out_of_bounds);
    if (!valid || out_of_bounds || !read_key(entry.bytes, "name", &name_value)) return false;
    ProjectGlobalSetting setting;
    setting.property = stringify(name_value.bytes);
    if (!is_project_global(setting.property)) continue;
    OwnedVariant dictionary;
    const GDExtensionConstVariantPtr args[1] = {name_value.bytes};
    g_iface.object_method_bind_call(value_bind, settings, args, 1, dictionary.bytes, &error);
    if (error.error != GDEXTENSION_CALL_OK) return false;
    // The engine converts anything else to an empty Dictionary.
    if (g_iface.variant_get_type(dictionary.bytes) == GDEXTENSION_VARIANT_TYPE_DICTIONARY) {
      OwnedVariant type, value;
      setting.has_type = read_key(dictionary.bytes, "type", &type);
      setting.has_value = read_key(dictionary.bytes, "value", &value);
      if (setting.has_type) setting.type = stringify(type.bytes);
      if (setting.has_value) {
        setting.value = read_global_value(value.bytes);
        setting.path = stringify(value.bytes);
      }
    }
    out->push_back(std::move(setting));
  }
  return true;
}

// The resource that `path` names, as the value a call with it would give; nothing when the engine
// does not hold it loaded.
std::optional<GlobalValue> cached_resource(const std::string &path) {
  if (!engine_can_be_asked()) return std::nullopt;
  void *loader = singleton_object("ResourceLoader");
  const auto has_cached = method_bind("ResourceLoader", "has_cached", kLoaderHasCached);
  const auto get_cached = method_bind("ResourceLoader", "get_cached_ref", kLoaderGetCachedRef);
  const GDExtensionVariantFromTypeConstructorFunc from_object =
      g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT);
  if (loader == nullptr || has_cached == nullptr || get_cached == nullptr || from_object == nullptr) {
    return std::nullopt;
  }
  OwnedText text(path);
  const GDExtensionConstTypePtr args[1] = {text.bytes};
  std::uint8_t cached = 0;
  g_iface.object_method_bind_ptrcall(has_cached, loader, args, &cached);
  if (!cached) return std::nullopt;
  void *ref = nullptr;  // a Ref<Resource>
  g_iface.object_method_bind_ptrcall(get_cached, loader, args, &ref);
  if (ref == nullptr) return std::nullopt;
  void *object = g_iface.ref_get_object(&ref);
  std::optional<GlobalValue> value;
  if (object != nullptr) {
    OwnedVariant held;
    from_object(held.bytes, &object);
    value = read_global_value(held.bytes);
  }
  g_iface.ref_set_object(&ref, nullptr);
  return value;
}

}  // namespace

void project_globals_state(bool at_load) {
  if (g_decided) return;
  g_decided = true;
  Mirror &mirror = mirror_instance();
  std::vector<ProjectGlobalSetting> settings;
  const char *refusal = project_statement_refusal(root_process_frame(),
                                                  mirror.global_shader_call_count(), at_load);
  if (refusal == nullptr && !read_settings(&settings)) refusal = "the settings cannot be read";
  if (refusal != nullptr) {
    log_line(std::string("GRC_GLOBALS=project refused (") + refusal + ")");
    return;
  }
  ProjectGlobals project = read_project_globals(settings, cached_resource);
  if (!mirror.state_project_globals(project.declared)) return;
  log_line("project declares " + std::to_string(project.declared.size()) + " (" +
           std::to_string(project.unresolved.size()) + " samplers not loaded yet)");
  g_unresolved = std::move(project.unresolved);
}

void project_globals_resolve() {
  if (g_unresolved.empty()) return;
  Mirror &mirror = mirror_instance();
  const std::vector<std::string> resolved = resolve_project_samplers(
      &g_unresolved, cached_resource, [&mirror](const std::string &name, const GlobalValue &value) {
        return mirror.resolve_project_global(name, value);
      });
  for (const std::string &name : resolved) {
    materialize_global_texture(name);  // as a call that names it does
  }
  if (!resolved.empty()) {
    log_line(std::to_string(resolved.size()) + " project samplers found at startup");
  }
}

}  // namespace rs
}  // namespace grc
