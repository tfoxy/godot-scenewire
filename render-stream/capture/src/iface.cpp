#include "iface.h"

#include <algorithm>
#include <atomic>
#include <list>
#include <string_view>
#include <cstring>
#include <vector>

namespace grc {

Iface g_iface;
bool g_root_finalized = false;

namespace {

template <typename T>
bool bind_one(GDExtensionInterfaceGetProcAddress get_proc_address, const char *name, T *slot) {
  *slot = reinterpret_cast<T>(get_proc_address(name));
  if (*slot == nullptr) {
    if (g_iface.missing.empty()) {
      g_iface.missing = name;
    }
    return false;
  }
  return true;
}

struct Legacy {
  GDExtensionInterfaceGetProcAddress resolve = nullptr;
  GDExtensionInterfaceGetGodotVersion version = nullptr;
  GDExtensionInterfaceStringNewWithLatin1Chars latin1 = nullptr;
  GDExtensionInterfaceStringNewWithUtf8CharsAndLen utf8 = nullptr;
  GDExtensionInterfaceClassdbRegisterExtensionClass add = nullptr;
  GDExtensionInterfaceClassdbConstructObject construct = nullptr;
  GDExtensionPtrConstructor name = nullptr;
  GDExtensionPtrDestructor drop_string = nullptr;
  GDExtensionPtrConstructor bytes = nullptr;
  GDExtensionPtrDestructor drop_bytes = nullptr;
  GDExtensionPtrBuiltInMethod size = nullptr;
  GDExtensionInterfacePackedByteArrayOperatorIndexConst index = nullptr;
  // The older struct's userdata. Kept until the next load: an instance may outlive its registration.
  std::list<GDExtensionClassCreationInfo4> classes;
};
Legacy legacy;
std::atomic<std::int64_t> copies{0};

void version2(GDExtensionGodotVersion2 *out) {
  GDExtensionGodotVersion v{};
  legacy.version(&v);
  *out = {};
  out->major = v.major;
  out->minor = v.minor;
  out->patch = v.patch;
  out->hex = (v.major << 16) | (v.minor << 8) | v.patch;
  out->string = v.string;
}

void new_name(void *out, const char *text, GDExtensionBool) {
  void *string = nullptr;
  legacy.latin1(&string, text);
  const void *args[] = {&string};
  legacy.name(out, args);
  legacy.drop_string(&string);
}

GDExtensionInt new_utf8(void *out, const char *text, GDExtensionInt length) {
  legacy.utf8(out, text, length);
  return 0;
}

// 4.1.1's variant_iter_get advances the iterator and returns whether it could, not the entry
// (core/extension/gdextension_interface.cpp). A dictionary's iterator is the key, and an
// array's or packed array's is the index.
void iter_entry(const void *self, void *iter, void *out, GDExtensionBool *valid) {
  if (g_iface.variant_get_type(self) == GDEXTENSION_VARIANT_TYPE_DICTIONARY) {
    g_iface.variant_new_copy(out, iter);
    *valid = true;
    return;
  }
  std::int64_t index = 0;
  GDExtensionBool out_of_bounds = false;
  g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_INT)(&index, iter);
  g_iface.variant_get_indexed(self, index, out, valid, &out_of_bounds);
  if (out_of_bounds) *valid = false;
}

void register_class(void *library, const void *name, const void *parent,
                    const GDExtensionClassCreationInfo4 *info) {
  g_iface.class_error.clear();
  if (!info->is_exposed || info->is_runtime || info->icon_path || info->free_property_list_func ||
      info->validate_property_func || info->notification_func || info->recreate_instance_func ||
      info->get_virtual_func || info->get_virtual_call_data_func || info->call_virtual_with_data_func ||
      !info->create_instance_func || !info->free_instance_func) {
    g_iface.class_error = "unsupported extension class callback or flag";
    return;
  }
  auto &kept = legacy.classes.emplace_back(*info);
  GDExtensionClassCreationInfo old{};
  old.is_virtual = info->is_virtual;
  old.is_abstract = info->is_abstract;
  old.set_func = info->set_func;
  old.get_func = info->get_func;
  old.get_property_list_func = info->get_property_list_func;
  old.property_can_revert_func = info->property_can_revert_func;
  old.property_get_revert_func = info->property_get_revert_func;
  old.to_string_func = info->to_string_func;
  old.reference_func = info->reference_func;
  old.unreference_func = info->unreference_func;
  old.class_userdata = &kept;
  old.create_instance_func = [](void *data) {
    auto &ci = *static_cast<GDExtensionClassCreationInfo4 *>(data);
    return ci.create_instance_func(ci.class_userdata, false);
  };
  old.free_instance_func = [](void *data, void *instance) {
    auto &ci = *static_cast<GDExtensionClassCreationInfo4 *>(data);
    ci.free_instance_func(ci.class_userdata, instance);
  };
  legacy.add(library, name, parent, &old);
}

GDExtensionInterfaceFunctionPtr legacy_resolve(const char *name) {
  using Fn = GDExtensionInterfaceFunctionPtr;
  const std::string_view key(name);
  if (key == "get_godot_version2") return reinterpret_cast<Fn>(version2);
  if (key == "string_name_new_with_latin1_chars") return reinterpret_cast<Fn>(new_name);
  if (key == "string_new_with_utf8_chars_and_len2") return reinterpret_cast<Fn>(new_utf8);
  if (key == "classdb_register_extension_class4") return reinterpret_cast<Fn>(register_class);
  if (key == "classdb_construct_object2") return reinterpret_cast<Fn>(legacy.construct);
  if (key == "variant_iter_get")
    return g_iface.variant_new_copy && g_iface.variant_get_indexed ? reinterpret_cast<Fn>(iter_entry)
                                                                   : nullptr;
  if (key == "register_main_loop_callbacks" || key == "callable_custom_create2" ||
      key == "image_ptr") return nullptr;
  return legacy.resolve(name);
}

template <typename T>
bool older(const char *name, const char *replacement, T *slot) {
  if (bind_one(legacy.resolve, name, slot)) return true;
  g_iface.missing = std::string(replacement) + " or " + name;
  return false;
}

bool select_interface(GDExtensionInterfaceGetProcAddress &resolve) {
  legacy = {};
  legacy.resolve = resolve;
  legacy.version = reinterpret_cast<GDExtensionInterfaceGetGodotVersion>(resolve("get_godot_version"));
  if (!legacy.version) {
    if (!resolve("get_godot_version2")) g_iface.missing = "get_godot_version2 or get_godot_version";
    return true;  // the load binds what there is and reports the first miss
  }
  GDExtensionGodotVersion v{};
  legacy.version(&v);
  if (v.major != 4 || v.minor != 1 || v.patch != 1) return true;
  if (!older("string_new_with_latin1_chars", "string_name_new_with_latin1_chars", &legacy.latin1) ||
      !older("classdb_register_extension_class", "classdb_register_extension_class4", &legacy.add) ||
      !older("classdb_construct_object", "classdb_construct_object2", &legacy.construct) ||
      !older("string_new_with_utf8_chars_and_len", "string_new_with_utf8_chars_and_len2", &legacy.utf8)) return false;
  g_iface.object_callbacks = true;
  resolve = legacy_resolve;
  return true;
}

bool init_legacy_builtins() {
  legacy.name = g_iface.variant_get_ptr_constructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME, 2);
  legacy.drop_string = g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING);
  if (!legacy.name || !legacy.drop_string) {
    g_iface.missing = "string_name_new_with_latin1_chars or StringName(String)";
    return false;
  }
  constexpr auto bytes = GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY;
  legacy.bytes = g_iface.variant_get_ptr_constructor(bytes, 0);
  legacy.drop_bytes = g_iface.variant_get_ptr_destructor(bytes);
  legacy.index = reinterpret_cast<GDExtensionInterfacePackedByteArrayOperatorIndexConst>(
      legacy.resolve("packed_byte_array_operator_index_const"));
  if (g_iface.variant_get_ptr_builtin_method) {
    StringName size("size");
    legacy.size = g_iface.variant_get_ptr_builtin_method(bytes, size.ptr(), 3173160232LL);
  }
  if (legacy.bytes && legacy.drop_bytes && legacy.index && legacy.size)
    g_iface.image_get_data = method_bind("Image", "get_data", 2362200018LL);
  return true;
}

struct PackedBytes {
  alignas(8) std::uint8_t slot[16];
  PackedBytes() { legacy.bytes(slot, nullptr); }
  ~PackedBytes() { legacy.drop_bytes(slot); }
};
}  // namespace

std::int64_t image_data_copies() { return copies.load(std::memory_order_relaxed); }

ImageBytes image_bytes(void *image, std::int64_t size) {
  if (g_iface.image_ptr) return {g_iface.image_ptr(image), size, {}};
  if (!g_iface.image_get_data || !image || size <= 0) return {};
  auto bytes = std::make_shared<PackedBytes>();
  g_iface.object_method_bind_ptrcall(g_iface.image_get_data, image, nullptr, bytes->slot);
  copies.fetch_add(1, std::memory_order_relaxed);
  GDExtensionInt actual = 0;
  legacy.size(bytes->slot, nullptr, &actual, 0);
  if (actual != size) return {};
  return {legacy.index(bytes->slot, 0), actual, std::move(bytes)};
}

// Image::_get_dst_image_size in 4.1 rounds each mip level to whole compression blocks
// before applying the format's pixel shift. Only ASTC_8x8 (not HDR) shifts by two.
std::int64_t image_shape_bytes(std::int64_t format, std::int64_t w, std::int64_t h, bool mipmaps) {
  constexpr int pixel[] = {1, 2, 1, 2, 3, 4, 2, 2, 4, 8, 12, 16, 2, 4, 6, 8, 4};
  if (format < 0 || format > 38 || w < 1 || h < 1 || w > 65535 || h > 65535) return -1;
  const int block = format < 17 ? 1 : format < 37 ? 4 : 8;
  const int bytes = format < 17 ? pixel[format] : 1;
  const int shift = format == 37 ? 2 : (format == 17 || format == 20 ||
      (format >= 25 && format <= 27) || format == 30 || format == 32);
  std::int64_t total = 0;
  for (;;) {
    const auto bw = (w + block - 1) / block * block;
    const auto bh = (h + block - 1) / block * block;
    total += (bw * bh * bytes) >> shift;
    if (!mipmaps || (w == 1 && h == 1)) return total;
    w = std::max<std::int64_t>(1, w >> 1);
    h = std::max<std::int64_t>(1, h >> 1);
  }
}

bool iface_load(GDExtensionInterfaceGetProcAddress get_proc_address,
                GDExtensionClassLibraryPtr library) {
  g_iface = Iface();
  g_root_finalized = false;
  forget_engine_lookups();
  g_iface.library = library;
  copies.store(0, std::memory_order_relaxed);
  if (!select_interface(get_proc_address)) return false;
  g_iface.object_get_instance_id = reinterpret_cast<GDExtensionInterfaceObjectGetInstanceId>(
      get_proc_address("object_get_instance_id"));
  g_iface.get_proc_address = get_proc_address;
  bool ok = true;
  ok &= bind_one(get_proc_address, "get_godot_version2", &g_iface.get_godot_version2);
  ok &= bind_one(get_proc_address, "global_get_singleton", &g_iface.global_get_singleton);
  ok &= bind_one(get_proc_address, "classdb_get_method_bind", &g_iface.classdb_get_method_bind);
  ok &= bind_one(get_proc_address, "object_method_bind_ptrcall",
                 &g_iface.object_method_bind_ptrcall);
  ok &= bind_one(get_proc_address, "string_name_new_with_latin1_chars",
                 &g_iface.string_name_new_with_latin1_chars);
  ok &= bind_one(get_proc_address, "string_new_with_utf8_chars",
                 &g_iface.string_new_with_utf8_chars);
  ok &= bind_one(get_proc_address, "string_to_utf8_chars", &g_iface.string_to_utf8_chars);
  ok &= bind_one(get_proc_address, "variant_get_ptr_destructor",
                 &g_iface.variant_get_ptr_destructor);
  if (!g_iface.object_callbacks)
    ok &= bind_one(get_proc_address, "register_main_loop_callbacks",
                   &g_iface.register_main_loop_callbacks);
  ok &= bind_one(get_proc_address, "variant_get_type", &g_iface.variant_get_type);
  ok &= bind_one(get_proc_address, "get_variant_to_type_constructor",
                 &g_iface.get_variant_to_type_constructor);
  ok &= bind_one(get_proc_address, "variant_get_ptr_constructor",
                 &g_iface.variant_get_ptr_constructor);
  // Optional (see iface.h): a miss is not recorded in `missing`.
  g_iface.variant_get_named = reinterpret_cast<GDExtensionInterfaceVariantGetNamed>(
      get_proc_address("variant_get_named"));
  g_iface.variant_stringify = reinterpret_cast<GDExtensionInterfaceVariantStringify>(
      get_proc_address("variant_stringify"));
  g_iface.ref_get_object =
      reinterpret_cast<GDExtensionInterfaceRefGetObject>(get_proc_address("ref_get_object"));
  g_iface.ref_set_object =
      reinterpret_cast<GDExtensionInterfaceRefSetObject>(get_proc_address("ref_set_object"));
  g_iface.classdb_get_class_tag = reinterpret_cast<GDExtensionInterfaceClassdbGetClassTag>(
      get_proc_address("classdb_get_class_tag"));
  g_iface.object_cast_to =
      reinterpret_cast<GDExtensionInterfaceObjectCastTo>(get_proc_address("object_cast_to"));
  g_iface.image_ptr =
      reinterpret_cast<GDExtensionInterfaceImagePtr>(get_proc_address("image_ptr"));
  g_iface.get_variant_from_type_constructor =
      reinterpret_cast<GDExtensionInterfaceGetVariantFromTypeConstructor>(
          get_proc_address("get_variant_from_type_constructor"));
  g_iface.variant_destroy =
      reinterpret_cast<GDExtensionInterfaceVariantDestroy>(get_proc_address("variant_destroy"));
  g_iface.variant_new_copy =
      reinterpret_cast<GDExtensionInterfaceVariantNewCopy>(get_proc_address("variant_new_copy"));
  g_iface.variant_booleanize =
      reinterpret_cast<GDExtensionInterfaceVariantBooleanize>(get_proc_address("variant_booleanize"));
  g_iface.variant_call =
      reinterpret_cast<GDExtensionInterfaceVariantCall>(get_proc_address("variant_call"));
  g_iface.variant_construct =
      reinterpret_cast<GDExtensionInterfaceVariantConstruct>(get_proc_address("variant_construct"));
  g_iface.variant_get_indexed = reinterpret_cast<GDExtensionInterfaceVariantGetIndexed>(
      get_proc_address("variant_get_indexed"));
  g_iface.variant_get_ptr_builtin_method =
      reinterpret_cast<GDExtensionInterfaceVariantGetPtrBuiltinMethod>(
          get_proc_address("variant_get_ptr_builtin_method"));
  g_iface.array_operator_index_const = reinterpret_cast<GDExtensionInterfaceArrayOperatorIndexConst>(
      get_proc_address("array_operator_index_const"));
  g_iface.classdb_construct_object2 = reinterpret_cast<GDExtensionInterfaceClassdbConstructObject2>(
      get_proc_address("classdb_construct_object2"));
  g_iface.object_destroy =
      reinterpret_cast<GDExtensionInterfaceObjectDestroy>(get_proc_address("object_destroy"));
  g_iface.object_method_bind_call = reinterpret_cast<GDExtensionInterfaceObjectMethodBindCall>(
      get_proc_address("object_method_bind_call"));
  g_iface.callable_custom_create2 = reinterpret_cast<GDExtensionInterfaceCallableCustomCreate2>(
      get_proc_address("callable_custom_create2"));
  g_iface.object_get_instance_from_id =
      reinterpret_cast<GDExtensionInterfaceObjectGetInstanceFromId>(
          get_proc_address("object_get_instance_from_id"));
  if (ok && g_iface.object_callbacks) ok = init_legacy_builtins();
  g_iface.complete = ok;
  return ok;
}

StringName::StringName(const char *latin1) {
  if (g_iface.string_name_new_with_latin1_chars == nullptr) {
    return;
  }
  g_iface.string_name_new_with_latin1_chars(&opaque_, latin1, /*p_is_static=*/false);
  valid_ = true;
}

StringName::~StringName() {
  if (!valid_ || g_iface.variant_get_ptr_destructor == nullptr) {
    return;
  }
  GDExtensionPtrDestructor destructor =
      g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME);
  if (destructor != nullptr) {
    destructor(&opaque_);
  }
}

GDExtensionMethodBindPtr method_bind(const char *class_name, const char *method_name,
                                     int64_t hash) {
  if (g_iface.classdb_get_method_bind == nullptr) {
    return nullptr;
  }
  // The environment description runs before profile selection. The original interface
  // has neither renderer name, and ClassDB logs an error even for a missing optional bind.
  if (g_iface.object_callbacks && std::strcmp(class_name, "RenderingServer") == 0 &&
      (std::strcmp(method_name, "get_current_rendering_driver_name") == 0 ||
       std::strcmp(method_name, "get_current_rendering_method") == 0)) return nullptr;
  StringName klass(class_name);
  StringName method(method_name);
  return g_iface.classdb_get_method_bind(klass.ptr(), method.ptr(),
                                         static_cast<GDExtensionInt>(hash));
}

bool call_int_getter(GDExtensionMethodBindPtr bind, void *instance, int64_t *out) {
  if (bind == nullptr || instance == nullptr || g_iface.object_method_bind_ptrcall == nullptr) {
    return false;
  }
  int64_t value = 0;
  g_iface.object_method_bind_ptrcall(bind, instance, nullptr, &value);
  *out = value;
  return true;
}

bool call_string_getter(GDExtensionMethodBindPtr bind, void *instance, std::string *out) {
  if (bind == nullptr || instance == nullptr || g_iface.object_method_bind_ptrcall == nullptr ||
      g_iface.string_new_with_utf8_chars == nullptr || g_iface.string_to_utf8_chars == nullptr ||
      g_iface.variant_get_ptr_destructor == nullptr) {
    return false;
  }
  // Godot's ptrcall return encoding assigns into an existing String, so one has
  // to be constructed before the call and destroyed after it.
  void *opaque = nullptr;
  g_iface.string_new_with_utf8_chars(&opaque, "");
  g_iface.object_method_bind_ptrcall(bind, instance, nullptr, &opaque);
  GDExtensionInt needed = g_iface.string_to_utf8_chars(&opaque, nullptr, 0);
  std::string text;
  if (needed > 0 && needed < (1 << 16)) {
    std::vector<char> buffer(static_cast<size_t>(needed) + 1, '\0');
    GDExtensionInt written = g_iface.string_to_utf8_chars(&opaque, buffer.data(), needed);
    if (written > 0) {
      text.assign(buffer.data(), static_cast<size_t>(std::min(written, needed)));
    }
  }
  GDExtensionPtrDestructor destructor =
      g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING);
  if (destructor != nullptr) {
    destructor(&opaque);
  }
  *out = text;
  return true;
}

void *singleton_object(const char *name) {
  if (g_iface.global_get_singleton == nullptr) {
    return nullptr;
  }
  StringName sn(name);
  return g_iface.global_get_singleton(sn.ptr());
}

std::string singleton_string(const char *singleton, const char *class_name,
                             const char *method_name, int64_t hash) {
  void *instance = singleton_object(singleton);
  if (instance == nullptr) {
    return std::string();
  }
  GDExtensionMethodBindPtr bind = method_bind(class_name, method_name, hash);
  if (bind == nullptr) {
    return std::string();
  }
  std::string text;
  if (!call_string_getter(bind, instance, &text)) {
    return std::string();
  }
  return text;
}

bool call_object_getter(GDExtensionMethodBindPtr bind, void *instance, void **out) {
  if (bind == nullptr || instance == nullptr || g_iface.object_method_bind_ptrcall == nullptr) {
    return false;
  }
  void *object = nullptr;
  g_iface.object_method_bind_ptrcall(bind, instance, nullptr, &object);
  *out = object;
  return true;
}

bool call_rid_getter(GDExtensionMethodBindPtr bind, void *instance, uint64_t *out) {
  return call_value_getter(bind, instance, out, sizeof(uint64_t));
}

bool call_value_getter(GDExtensionMethodBindPtr bind, void *instance, void *out, size_t size) {
  if (bind == nullptr || instance == nullptr || g_iface.object_method_bind_ptrcall == nullptr ||
      size > 64) {
    return false;
  }
  // Aligned scratch the size of the largest value read here, so a callee that
  // writes its full type never writes past the caller's object.
  alignas(16) unsigned char scratch[64] = {};
  g_iface.object_method_bind_ptrcall(bind, instance, nullptr, scratch);
  std::memcpy(out, scratch, size);
  return true;
}

bool call_void_vector2i(GDExtensionMethodBindPtr bind, void *instance, int32_t x, int32_t y) {
  if (bind == nullptr || instance == nullptr || g_iface.object_method_bind_ptrcall == nullptr) {
    return false;
  }
  // core/math/vector2i.h: struct Vector2i { int32_t x, y; } (8 bytes).
  alignas(8) int32_t value[2] = {x, y};
  const GDExtensionConstTypePtr args[1] = {value};
  // A void method writes nothing to r_ret; a scratch slot keeps that true even
  // if a future engine returned a value.
  alignas(16) unsigned char scratch[64] = {};
  g_iface.object_method_bind_ptrcall(bind, instance, args, scratch);
  return true;
}

RefHolder::~RefHolder() { release(); }

bool RefHolder::call(GDExtensionMethodBindPtr bind, void *instance) {
  release();
  if (bind == nullptr || instance == nullptr || g_iface.object_method_bind_ptrcall == nullptr ||
      g_iface.ref_get_object == nullptr || g_iface.ref_set_object == nullptr) {
    return false;
  }
  slot_ = nullptr;
  g_iface.object_method_bind_ptrcall(bind, instance, nullptr, &slot_);
  filled_ = true;
  return true;
}

bool RefHolder::call_args(GDExtensionMethodBindPtr bind, void *instance,
                          const void *const *args) {
  release();
  if (bind == nullptr || g_iface.object_method_bind_ptrcall == nullptr ||
      g_iface.ref_get_object == nullptr || g_iface.ref_set_object == nullptr) {
    return false;
  }
  slot_ = nullptr;
  g_iface.object_method_bind_ptrcall(bind, instance, args, &slot_);
  filled_ = true;
  return true;
}

void *RefHolder::object() const {
  if (!filled_ || g_iface.ref_get_object == nullptr) {
    return nullptr;
  }
  return g_iface.ref_get_object(&slot_);
}

void RefHolder::release() {
  if (filled_ && g_iface.ref_set_object != nullptr) {
    g_iface.ref_set_object(&slot_, nullptr);
  }
  filled_ = false;
  slot_ = nullptr;
}

void *cast_to(void *object, const char *class_name) {
  if (object == nullptr || g_iface.classdb_get_class_tag == nullptr ||
      g_iface.object_cast_to == nullptr) {
    return nullptr;
  }
  StringName name(class_name);
  void *tag = g_iface.classdb_get_class_tag(name.ptr());
  if (tag == nullptr) {
    return nullptr;
  }
  return g_iface.object_cast_to(object, tag);
}

}  // namespace grc
