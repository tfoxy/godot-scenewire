// Bindings to the subset of the GDExtension C interface this library uses,
// plus the small method-bind helpers that let it ask the engine questions
// without ever calling an unidentified vtable slot.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "gdextension_interface.h"

namespace grc {

class StringName;

struct Iface {
  GDExtensionClassLibraryPtr library = nullptr;
  // The original interface uses object methods in place of custom callables.
  bool object_callbacks = false;
  std::string class_error;
  // CAR6: kept so optional modules (rs_carrier_gd's class registration) resolve their own
  // interface functions; never part of `complete`.
  GDExtensionInterfaceGetProcAddress get_proc_address = nullptr;
  GDExtensionInterfaceGetGodotVersion2 get_godot_version2 = nullptr;
  GDExtensionInterfaceGlobalGetSingleton global_get_singleton = nullptr;
  GDExtensionInterfaceClassdbGetMethodBind classdb_get_method_bind = nullptr;
  GDExtensionInterfaceObjectMethodBindPtrcall object_method_bind_ptrcall = nullptr;
  // PM5: optional (the pre-draw pump's emit_signal, a vararg method); null when unavailable.
  GDExtensionInterfaceObjectMethodBindCall object_method_bind_call = nullptr;
  GDExtensionInterfaceStringNameNewWithLatin1Chars string_name_new_with_latin1_chars = nullptr;
  GDExtensionInterfaceStringNewWithUtf8Chars string_new_with_utf8_chars = nullptr;
  GDExtensionInterfaceStringToUtf8Chars string_to_utf8_chars = nullptr;
  GDExtensionInterfaceVariantGetPtrDestructor variant_get_ptr_destructor = nullptr;
  GDExtensionInterfaceRegisterMainLoopCallbacks register_main_loop_callbacks = nullptr;
  // Gate 5.5: a material parameter's Variant is read
  // through its own type's constructor, never assumed to be any one C++ class; a StringName
  // (a param name) is read through the builtin String(StringName) constructor, constructor index
  // 2 in STRING's registration order (core/variant/variant_construct.cpp:79-82: no-args, from
  // String, from StringName, from NodePath).
  GDExtensionInterfaceVariantGetType variant_get_type = nullptr;
  // canvas2d: what a global shader parameter's value is read through (rs_variant.h
  // read_global_value).
  GDExtensionInterfaceVariantBooleanize variant_booleanize = nullptr;
  GDExtensionInterfaceVariantCall variant_call = nullptr;
  GDExtensionInterfaceVariantConstruct variant_construct = nullptr;
  GDExtensionInterfaceVariantGetIndexed variant_get_indexed = nullptr;
  // Optional: GRC_GLOBALS=project reads the settings' dictionaries with these.
  GDExtensionInterfaceVariantGetNamed variant_get_named = nullptr;
  GDExtensionInterfaceVariantStringify variant_stringify = nullptr;
  GDExtensionInterfaceGetVariantToTypeConstructor get_variant_to_type_constructor = nullptr;
  GDExtensionInterfaceVariantGetPtrConstructor variant_get_ptr_constructor = nullptr;

  // True when every required function or its adapter resolved.
  bool complete = false;

  // Used only by the root query (rs_root_query). Resolved by
  // iface_load but not part of `complete`: a host without them still runs the
  // gate -1 capture, and the root query reports `root-query-failed`.
  GDExtensionInterfaceRefGetObject ref_get_object = nullptr;
  GDExtensionInterfaceRefSetObject ref_set_object = nullptr;
  GDExtensionInterfaceClassdbGetClassTag classdb_get_class_tag = nullptr;
  GDExtensionInterfaceObjectCastTo object_cast_to = nullptr;
  // Older interfaces only expose a PackedByteArray copy through Image.get_data.
  GDExtensionMethodBindPtr image_get_data = nullptr;
  bool image_access() const { return image_ptr || image_get_data; }
  GDExtensionInterfaceImagePtr image_ptr = nullptr;
  // G8r (rs_adopt.cpp, lazy resource adoption): the Variant, Array and Dictionary access the
  // TextServer, resource-cache and mesh read-backs need. Optional like the above: a host without
  // them refuses GRC_ADOPT=arm at arm (`adopt-unavailable`).
  GDExtensionInterfaceGetVariantFromTypeConstructor get_variant_from_type_constructor = nullptr;
  GDExtensionInterfaceVariantDestroy variant_destroy = nullptr;
  // LAR3 (rs_registry.h RegistryValue): the registry keeps a material parameter's Variant by copy.
  // Optional: without it the registry records no parameter values (they fall to the residual).
  GDExtensionInterfaceVariantNewCopy variant_new_copy = nullptr;
  GDExtensionInterfaceVariantGetPtrBuiltinMethod variant_get_ptr_builtin_method = nullptr;
  GDExtensionInterfaceArrayOperatorIndexConst array_operator_index_const = nullptr;
  // G8m (rs_adopt.cpp, pre-arm materials and shaders): the temporary Shader (D11), the
  // SceneTree.node_added callable that keeps the node map current, and the map's lookups.
  // Optional like the above: a host without them refuses GRC_ADOPT=arm (`adopt-unavailable`).
  GDExtensionInterfaceClassdbConstructObject2 classdb_construct_object2 = nullptr;
  GDExtensionInterfaceObjectDestroy object_destroy = nullptr;
  GDExtensionInterfaceCallableCustomCreate2 callable_custom_create2 = nullptr;
  GDExtensionInterfaceObjectGetInstanceFromId object_get_instance_from_id = nullptr;
  GDExtensionInterfaceObjectGetInstanceId object_get_instance_id = nullptr;
  // Name of the first interface function that failed to resolve, if any.
  std::string missing;
};

extern Iface g_iface;

struct ImageBytes {
  const std::uint8_t *data = nullptr;
  std::int64_t size = -1;
  std::shared_ptr<void> hold;  // Keeps the returned PackedByteArray alive, if copied.
};

// Direct bytes borrow the caller's Image. A copied array must match the shape exactly.
ImageBytes image_bytes(void *image, std::int64_t size);
std::int64_t image_shape_bytes(std::int64_t format, std::int64_t width, std::int64_t height,
                               bool mipmaps);
std::int64_t image_data_copies();

// Main-thread scene lifetime barrier; engine singletons and builtins remain available.
extern bool g_root_finalized;

// Resolves the interface functions. Returns false (and fills `g_iface.missing`)
// if the host does not provide one of them.
bool iface_load(GDExtensionInterfaceGetProcAddress get_proc_address,
                GDExtensionClassLibraryPtr library);

// Scoped StringName, destroyed through the engine's own destructor.
class StringName {
 public:
  explicit StringName(const char *latin1);
  ~StringName();
  StringName(const StringName &) = delete;
  StringName &operator=(const StringName &) = delete;

  GDExtensionConstStringNamePtr ptr() const { return &opaque_; }

 private:
  mutable void *opaque_ = nullptr;
  bool valid_ = false;
};

// Ordinary Callable(object, method). Reconstructing it for disconnect compares equal.
class ObjectCallable {
 public:
  ObjectCallable(void *target, const char *method) {
    if (!target || !g_iface.variant_get_ptr_constructor || !g_iface.variant_get_ptr_destructor) return;
    const auto make = g_iface.variant_get_ptr_constructor(GDEXTENSION_VARIANT_TYPE_CALLABLE, 2);
    drop_ = g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_CALLABLE);
    if (!make || !drop_) {
      drop_ = nullptr;
      return;
    }
    StringName name(method);
    const void *args[] = {&target, name.ptr()};
    make(data_, args);
  }
  ObjectCallable(const ObjectCallable &) = delete;
  ObjectCallable &operator=(const ObjectCallable &) = delete;
  ~ObjectCallable() { if (drop_) drop_(data_); }
  const void *ptr() const { return drop_ ? data_ : nullptr; }

 private:
  alignas(8) unsigned char data_[16]{};
  GDExtensionPtrDestructor drop_ = nullptr;
};

// Looks up a ClassDB method bind. Returns nullptr when the engine does not have
// that method at that hash; callers treat that as a refusal, never a crash.
GDExtensionMethodBindPtr method_bind(const char *class_name, const char *method_name,
                                     int64_t hash);

// The engine lookups below cost two StringName constructions and a ClassDB probe under its lock,
// which is too much for a getter read on every frame. Each holder resolves once and keeps the
// answer until the epoch moves: iface_load and root finalization advance it. Engine classes never
// leave ClassDB before then. A miss is not kept, so a class registered later is still found.
// Main thread only, like the calls they serve.
inline std::uint32_t g_engine_lookup_epoch = 1;
inline void forget_engine_lookups() { ++g_engine_lookup_epoch; }

template <typename T>
class EngineLookup {
 public:
  template <typename Resolve>
  T get(Resolve resolve) {
    if (epoch_ != g_engine_lookup_epoch) {
      value_ = resolve();
      epoch_ = value_ != nullptr ? g_engine_lookup_epoch : 0;
    }
    return value_;
  }

 private:
  T value_ = nullptr;
  std::uint32_t epoch_ = 0;  // 0: nothing resolved
};

// `int64_t`-returning ptrcall on a bound method with no arguments. Godot's
// ptrcall encodes every integer and enum return as int64_t.
bool call_int_getter(GDExtensionMethodBindPtr bind, void *instance, int64_t *out);

// String-returning ptrcall on a bound method with no arguments. The engine
// assigns into an already-constructed String, so one is constructed here first
// and destroyed afterwards.
bool call_string_getter(GDExtensionMethodBindPtr bind, void *instance, std::string *out);

// Convenience: look up `class_name::method_name` and call it as a string getter
// on `instance`. Returns an empty string when anything is unavailable.
std::string singleton_string(const char *singleton, const char *class_name,
                             const char *method_name, int64_t hash);

// The engine singleton object, or nullptr when it is not registered yet.
void *singleton_object(const char *name);

// --- read-only getters for the gate-0 root query ------------------------------
//
// Each one ptrcalls a bound, argument-less, read-only method and decodes the
// return slot the way core/variant/method_ptrcall.h encodes it. Each returns
// false (leaving `out` untouched) when the bind, the instance or an interface
// function it needs is missing.

// Object-pointer return (`PtrToArg<T *>::encode`, method_ptrcall.h:256-258).
bool call_object_getter(GDExtensionMethodBindPtr bind, void *instance, void **out);

// RID return: one uint64 (`PtrToArg<RID>`).
bool call_rid_getter(GDExtensionMethodBindPtr bind, void *instance, uint64_t *out);

// A plain value return (Transform2D, Rect2, Color): the engine assigns the
// value into the slot, so `size` bytes are written.
bool call_value_getter(GDExtensionMethodBindPtr bind, void *instance, void *out, size_t size);

// --- the one write: gate 1's GRC_ROOT_SIZE=enforce-min-size ------------------
//
// ptrcall of a bound method that takes one `Vector2i` (two int32, passed by
// pointer: `PtrToArg<const Vector2i &>::convert` reads the value the argument
// pointer points at) and returns nothing. Returns false when the bind, the
// instance or ptrcall is missing; it cannot report the callee's own failure,
// so callers read the effect back.
bool call_void_vector2i(GDExtensionMethodBindPtr bind, void *instance, int32_t x, int32_t y);

// A `Ref<T>` return. ptrcall assigns into a `Ref<RefCounted>` slot, which takes
// a reference (core/object/ref_counted.h:251-254). The holder passes a zeroed,
// pointer-sized slot, reads the object with ref_get_object, and drops the
// reference again with ref_set_object(slot, nullptr), which calls
// reference_ptr(nullptr) and so unrefs
// (core/extension/gdextension_interface.cpp:1436-1442).
class RefHolder {
 public:
  RefHolder() = default;
  ~RefHolder();
  RefHolder(const RefHolder &) = delete;
  RefHolder &operator=(const RefHolder &) = delete;

  // Calls `bind` on `instance` into the slot. Returns false when anything
  // needed is missing; object() is then nullptr.
  bool call(GDExtensionMethodBindPtr bind, void *instance);
  // HTR: a bound method with arguments, or a static one (`instance` nullptr), into the slot.
  bool call_args(GDExtensionMethodBindPtr bind, void *instance, const void *const *args);
  void *object() const;
  // Drops the reference now (also done by the destructor). Idempotent.
  void release();

 private:
  void *slot_ = nullptr;  // a Ref<RefCounted>: one pointer, zero = null
  bool filled_ = false;
};

// `object` when it is an instance of `class_name` (or a subclass), else
// nullptr, via classdb_get_class_tag + object_cast_to.
void *cast_to(void *object, const char *class_name);

}  // namespace grc
