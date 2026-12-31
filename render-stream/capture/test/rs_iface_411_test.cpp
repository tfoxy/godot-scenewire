#include "iface.h"

#include <cstdio>
#include <cstring>
#include <string_view>

namespace {
using namespace grc;
using Fn = GDExtensionInterfaceFunctionPtr;
GDExtensionClassCreationInfo registered{};
std::string_view missing;
struct Value {
  GDExtensionVariantType type;
  std::int64_t number;
};
int object, releases, failures, drops;
std::uint8_t pixels[] = {1, 2, 3, 4};

void check(bool value, const char *label) {
  if (!value) {
    std::fprintf(stderr, "FAIL: %s\n", label);
    ++failures;
  }
}

Fn proc(const char *name) {
  std::string_view key(name);
  if (key == missing || key == "get_godot_version2" || key == "register_main_loop_callbacks" ||
      key == "callable_custom_create2" || key == "image_ptr" ||
      key == "classdb_register_extension_class4" || key == "classdb_construct_object2" ||
      key == "string_name_new_with_latin1_chars" || key == "string_new_with_utf8_chars_and_len2")
    return nullptr;
  if (key == "get_godot_version") return reinterpret_cast<Fn>(+[](GDExtensionGodotVersion *v) {
    *v = {4, 1, 1, "Godot Engine v4.1.1.stable.official"};
  });
  if (key == "classdb_register_extension_class") return reinterpret_cast<Fn>(
      +[](void *, const void *, const void *, const GDExtensionClassCreationInfo *ci) {
        registered = *ci;
      });
  if (key == "classdb_unregister_extension_class")
    return reinterpret_cast<Fn>(+[](void *, const void *) { registered = {}; });
  if (key == "string_new_with_latin1_chars")
    return reinterpret_cast<Fn>(+[](void *out, const char *s) { *static_cast<const char **>(out) = s; });
  if (key == "variant_get_ptr_constructor") return reinterpret_cast<Fn>(
      +[](GDExtensionVariantType type, int32_t index) -> GDExtensionPtrConstructor {
        if (type == GDEXTENSION_VARIANT_TYPE_STRING_NAME && index == 2)
          return +[](void *out, const void *const *args) { std::memcpy(out, args[0], sizeof(void *)); };
        if (type == GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY && index == 0)
          return +[](void *, const void *const *) {};
        return nullptr;
      });
  if (key == "variant_get_ptr_destructor") return reinterpret_cast<Fn>(
      +[](GDExtensionVariantType type) -> GDExtensionPtrDestructor {
        if (type == GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY) return +[](void *) { ++drops; };
        return +[](void *) {};
      });
  if (key == "classdb_get_method_bind") return reinterpret_cast<Fn>(
      +[](const void *, const void *, GDExtensionInt hash) -> GDExtensionMethodBindPtr {
        return hash == 2362200018LL ? &object : nullptr;
      });
  if (key == "object_method_bind_ptrcall") return reinterpret_cast<Fn>(
      +[](GDExtensionMethodBindPtr, void *, const void *const *, void *) {});
  if (key == "variant_get_ptr_builtin_method") return reinterpret_cast<Fn>(
      +[](GDExtensionVariantType, const void *, GDExtensionInt) -> GDExtensionPtrBuiltInMethod {
        return +[](void *, const void *const *, void *out, int) {
          *static_cast<GDExtensionInt *>(out) = sizeof(pixels);
        };
      });
  if (key == "packed_byte_array_operator_index_const")
    return reinterpret_cast<Fn>(+[](const void *, GDExtensionInt) -> const uint8_t * { return pixels; });
  if (key == "variant_get_type") return reinterpret_cast<Fn>(
      +[](const void *v) { return static_cast<const Value *>(v)->type; });
  if (key == "variant_new_copy") return reinterpret_cast<Fn>(
      +[](void *out, const void *v) { *static_cast<Value *>(out) = *static_cast<const Value *>(v); });
  if (key == "get_variant_to_type_constructor") return reinterpret_cast<Fn>(
      +[](GDExtensionVariantType) -> GDExtensionTypeFromVariantConstructorFunc {
        return +[](void *out, void *v) {
          *static_cast<std::int64_t *>(out) = static_cast<Value *>(v)->number;
        };
      });
  if (key == "variant_get_indexed") return reinterpret_cast<Fn>(
      +[](const void *, GDExtensionInt i, void *out, GDExtensionBool *valid, GDExtensionBool *oob) {
        *oob = i > 1;
        *valid = true;
        static_cast<Value *>(out)->number = 40 + i;
      });
  // The engine's own version moves the iterator and answers a bool.
  if (key == "variant_iter_get") return reinterpret_cast<Fn>(
      +[](const void *, void *iter, void *out, GDExtensionBool *valid) {
        ++static_cast<Value *>(iter)->number;
        *static_cast<Value *>(out) = {GDEXTENSION_VARIANT_TYPE_BOOL, 1};
        *valid = true;
      });
  return +[]() {};
}

void register_test_class(const void *name) {
  GDExtensionClassCreationInfo4 info{};
  info.is_exposed = true;
  info.class_userdata = &object;
  info.create_instance_func = [](void *user, GDExtensionBool) { return user; };
  info.free_instance_func = [](void *user, void *instance) {
    if (user == &object && instance == user) ++releases;
  };
  auto add = reinterpret_cast<GDExtensionInterfaceClassdbRegisterExtensionClass4>(
      g_iface.get_proc_address("classdb_register_extension_class4"));
  add(nullptr, name, name, &info);
}
}  // namespace

int main() {
  for (const auto &[old_name, new_name] : {
           std::pair{"get_godot_version", "get_godot_version2"},
           std::pair{"string_new_with_latin1_chars", "string_name_new_with_latin1_chars"},
           std::pair{"classdb_register_extension_class", "classdb_register_extension_class4"},
           std::pair{"classdb_construct_object", "classdb_construct_object2"},
           std::pair{"string_new_with_utf8_chars_and_len", "string_new_with_utf8_chars_and_len2"}}) {
    missing = old_name;
    check(!iface_load(proc, nullptr) && g_iface.missing.find(old_name) != std::string::npos &&
              g_iface.missing.find(new_name) != std::string::npos, old_name);
  }
  missing = {};
  check(iface_load(proc, nullptr), "load the old table");
  if (!g_iface.complete) return 1;
  GDExtensionGodotVersion2 version{};
  g_iface.get_godot_version2(&version);
  check(version.hex == 0x040101 && version.string, "version");
  StringName name("Test");
  register_test_class(name.ptr());
  void *instance = registered.create_instance_func(registered.class_userdata);
  registered.free_instance_func(registered.class_userdata, instance);
  check(instance == &object && releases == 1, "create and release with original userdata");
  auto remove = reinterpret_cast<GDExtensionInterfaceClassdbUnregisterExtensionClass>(
      g_iface.get_proc_address("classdb_unregister_extension_class"));
  remove(nullptr, name.ptr());
  check(!registered.class_userdata, "unregister");
  {
    auto bytes = image_bytes(&object, image_shape_bytes(5, 1, 1, false));
    check(bytes.hold && bytes.data == pixels && bytes.size == 4 && drops == 0 &&
              image_data_copies() == 1, "one counted image copy");
  }
  check(drops == 1, "image copy released");
  check(!image_bytes(&object, image_shape_bytes(5, 1, 2, false)).data && drops == 2,
        "wrong-size array refused");
  auto entry = reinterpret_cast<GDExtensionInterfaceVariantIterGet>(
      g_iface.get_proc_address("variant_iter_get"));
  Value map{GDEXTENSION_VARIANT_TYPE_DICTIONARY, 0}, list{GDEXTENSION_VARIANT_TYPE_ARRAY, 0};
  Value key{GDEXTENSION_VARIANT_TYPE_STRING, 7}, index{GDEXTENSION_VARIANT_TYPE_INT, 1}, got{};
  GDExtensionBool valid = false;
  entry(&map, &key, &got, &valid);
  check(valid && got.type == key.type && got.number == 7 && key.number == 7, "dictionary entry is the key");
  entry(&list, &index, &got, &valid);
  check(valid && got.number == 41 && index.number == 1, "array entry by index");
  index.number = 2;
  entry(&list, &index, &got, &valid);
  check(!valid, "array entry out of bounds");
  return failures ? 1 : 0;
}
