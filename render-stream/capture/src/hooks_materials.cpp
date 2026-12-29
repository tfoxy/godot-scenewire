#include "rs_dev_paths.h"
#include "rs_opacity.h"
#include "rs_hook_admission.h"
#include "rs_platform.h"
#include "hooks.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>

#include "abi.h"
#include "iface.h"
#include "report.h"
#include "rs_canvas_texture_shim.h"
#include "rs_mesh_payload.h"
#include "rs_mirror.h"
#include "rs_standby.h"
#include "rs_particles_shim.h"
#include "rs_registry.h"
#include "rs_resource_log.h"
#include "rs_sha256.h"
#include "rs_shader_clock.h"
#include "rs_shader_payload.h"
#include "rs_texture_decode.h"
#include "rs_texture_cache.h"
#include "rs_texture_delivery.h"
#include "rs_texture_payload.h"
#include "rs_texture_release.h"
#include "rs_evict.h"
#include "rs_payload_rest.h"
#include "rs_texture_worker.h"
#include "rs_variant.h"

#include "hooks_internal.h"

namespace grc {

namespace {
//    231: virtual RID shader_create_from_code(const String &, const String &) = 0;
//         (Strings not decoded)
using FnShaderCreateFromCode = RID (*)(void *, const void *, const void *);
//    233: virtual void shader_set_code(RID, const String &) = 0;   (String not decoded)
using FnShaderSetCode = void (*)(void *, RID, const void *);
//    267: virtual void material_set_param(RID, const StringName &, const Variant &) = 0;
//         (StringName and Variant not decoded)
using FnMaterialSetParam = void (*)(void *, RID, const void *, const void *);

struct HeldVariant {
  alignas(8) unsigned char data[40] = {};  // a Variant (24 B; 40 B on a double-precision build)
  bool made = false;
  // LS0: the held type cannot own an Object (anything but Object, Callable, Signal, Dictionary and
  // Array), so destroying it cannot free one and re-enter a hook: the registry may store a later
  // value over it under its lock.
  bool plain = false;
  HeldVariant() = default;
  HeldVariant(const HeldVariant &) = delete;
  HeldVariant &operator=(const HeldVariant &) = delete;
  ~HeldVariant() {
    if (made && g_iface.variant_destroy != nullptr) g_iface.variant_destroy(data);
  }
};

bool variant_type_plain(GDExtensionVariantType type) {
  return type != GDEXTENSION_VARIANT_TYPE_OBJECT && type != GDEXTENSION_VARIANT_TYPE_CALLABLE &&
         type != GDEXTENSION_VARIANT_TYPE_SIGNAL && type != GDEXTENSION_VARIANT_TYPE_DICTIONARY &&
         type != GDEXTENSION_VARIANT_TYPE_ARRAY;
}

rs::RegistryValue registry_held_variant(const void *variant, GDExtensionVariantType type) {
  if (variant == nullptr || g_iface.variant_new_copy == nullptr) {
    return nullptr;
  }
  auto held = std::make_shared<HeldVariant>();
  g_iface.variant_new_copy(held->data, variant);
  held->made = true;
  held->plain = variant_type_plain(type);
  return rs::RegistryValue(held, held->data);
}

// LS0: the registry's store-over-the-latest-value hook (rs::RegistryOverwrite). `held` is a
// registry-only HeldVariant; both it and the new value must be plain.
bool registry_overwrite_variant(const void *held, const void *variant) {
  HeldVariant *h = const_cast<HeldVariant *>(static_cast<const HeldVariant *>(held));
  const GDExtensionVariantType type = g_iface.variant_get_type(const_cast<GDExtensionVariantPtr>(variant));
  if (!h->made || !h->plain || !variant_type_plain(type)) {
    return false;
  }
  g_iface.variant_destroy(h->data);
  g_iface.variant_new_copy(h->data, variant);
  return true;
}

// LS0: a StringName copy that keeps a parameter name's identity (its data pointer) naming one string.
struct HeldStringName {
  alignas(8) unsigned char data[8] = {};
  bool made = false;
  HeldStringName() = default;
  HeldStringName(const HeldStringName &) = delete;
  HeldStringName &operator=(const HeldStringName &) = delete;
  ~HeldStringName() {
    if (made) {
      const GDExtensionPtrDestructor dtor =
          g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME);
      if (dtor != nullptr) dtor(data);
    }
  }
};

rs::RegistryValue registry_held_string_name(const void *name) {
  if (g_iface.variant_get_ptr_constructor == nullptr) {
    return nullptr;
  }
  const GDExtensionPtrConstructor copy =
      g_iface.variant_get_ptr_constructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME, 1);
  if (copy == nullptr) {
    return nullptr;
  }
  auto held = std::make_shared<HeldStringName>();
  const GDExtensionConstTypePtr args[1] = {name};
  copy(held->data, args);
  held->made = true;
  return rs::RegistryValue(held, held->data);
}

// A StringName is one pointer to the engine's interned data: equal pointers are equal names.
std::uintptr_t string_name_key(const void *name) {
  return name == nullptr ? 0 : *static_cast<const std::uintptr_t *>(name);
}

// LAR3: material_set_param into the registry as the server keeps it (material_storage.cpp): NIL
// and RID() erase the parameter, an Object is refused (no change), anything else is the value.
// LS0: the name is interned by the StringName's identity, and a plain value is stored over the
// parameter's previous one in place; the first sighting of a name decodes it once.
void registry_param(uint64_t material, const void *name, const void *value) {
  if (value == nullptr || g_iface.variant_get_type == nullptr) {
    return;
  }
  const GDExtensionVariantType type =
      g_iface.variant_get_type(const_cast<GDExtensionVariantPtr>(value));
  if (type == GDEXTENSION_VARIANT_TYPE_OBJECT) {
    return;
  }
  bool erase = type == GDEXTENSION_VARIANT_TYPE_NIL;
  if (type == GDEXTENSION_VARIANT_TYPE_RID && g_iface.get_variant_to_type_constructor != nullptr) {
    uint64_t id = 0;
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_RID)(
        &id, const_cast<GDExtensionVariantPtr>(value));
    erase = id == 0;
  }
  const std::uintptr_t key = string_name_key(name);
  rs::RegistryName interned;
  if (!erase) {
    switch (rs::registry_note_param_fast(material, key, value, &registry_overwrite_variant,
                                         &interned)) {
      case rs::RegistryParamFast::Recorded:
        return;
      case rs::RegistryParamFast::NeedValue:
        rs::registry_note_material_param(material, interned, registry_held_variant(value, type));
        return;
      case rs::RegistryParamFast::NeedName:
        break;
    }
  }
  interned = rs::registry_name_find(key);
  if (!interned) {
    interned = rs::registry_name_intern(key, rs::decode_string_name(name),
                                        key != 0 ? registry_held_string_name(name) : nullptr);
  }
  if (erase) {
    rs::registry_note_material_param(material, interned, nullptr);
    return;
  }
  rs::RegistryValue held = registry_held_variant(value, type);
  if (held != nullptr) {
    rs::registry_note_material_param(material, interned, std::move(held));
  }
}
}  // namespace

namespace hooks_impl {

// --- shader code and material parameter decode at the hook
// -----------------------------
//
// shader_create_from_code and shader_set_code copy the code as UTF-8, build the render-stream-
// shader/1 (GRP1) payload and hash it, exactly as copy_payload does for a texture's Image bytes
// and copy_mesh_surface does for a mesh surface. A D11 reason (TIME, screen texture, SDF, global
// uniform, a shader_type other than canvas_item) makes the shader `unsupported`; the D7
// CanvasItemMaterial recognizer runs regardless (a recognized engine-generated shader is never
// refused by D11, Q1e). `copy_ns` covers the UTF-8 decode and the payload encode, `scan_ns` the
// token scan and the template comparison, `hash_ns` the SHA-256 alone.
rs::ShaderCopy copy_shader_code_text(const std::string &code, uint64_t t0,
                                     rs::PayloadPtr *payload_out = nullptr) {
  rs::ShaderCopy copy;
  copy.code_bytes = static_cast<int64_t>(code.size());
  const uint64_t t_decode = now_ns();
  const rs::ShaderScan scan =
      rs::scan_shader_code(code, g_shader_time_carried.load(std::memory_order_relaxed));
  const rs::CanvasItemMaterialBuiltin builtin = rs::recognize_canvas_item_material(code);
  const uint64_t t_scan = now_ns();
  copy.mode = scan.mode;
  copy.uses = scan.uses;
  copy.globals = scan.globals;
  copy.globals_parsed = scan.globals_parsed;
  copy.builtin = builtin.recognized;
  copy.builtin_blend_mode = builtin.blend_mode;
  copy.builtin_light_mode = builtin.light_mode;
  copy.builtin_particles_animation = builtin.particles_animation;
  copy.scan_ns = static_cast<int64_t>(t_scan - t_decode);
  if (!scan.reason.empty()) {
    copy.status = "unsupported";
    copy.reason = scan.reason;
  } else {
    copy.status = "ok";
  }
  const std::string meta = rs::payload_meta(static_cast<uint64_t>(code.size()));
  if (rs::shader_payload_size(meta, static_cast<uint64_t>(code.size())) >
      g_resource_policy.max_payload_bytes) {
    copy.status = "unsupported";
    copy.reason = "payload-too-large";
    copy.copy_ns = static_cast<int64_t>(t_decode - t0);
    return copy;
  }
  auto payload = std::make_shared<rs::PayloadBytes>(rs::encode_payload(code));
  const uint64_t t_encode = now_ns();
  copy.hash = sha256_hex(payload->data(), payload->size());
  const uint64_t t_hash = now_ns();
  copy.payload_bytes = static_cast<int64_t>(payload->size());
  copy.copy_ns = static_cast<int64_t>((t_decode - t0) + (t_encode - t_scan));
  copy.hash_ns = static_cast<int64_t>(t_hash - t_encode);
  if (payload_out != nullptr) {
    *payload_out = std::move(payload);  // G55d: the mirror's shader table shares these bytes
  }
  return copy;
}
}  // namespace hooks_impl

namespace {

rs::ShaderCopy copy_shader_code(const void *code_ptr, rs::PayloadPtr *payload_out = nullptr) {
  const uint64_t t0 = now_ns();
  return copy_shader_code_text(rs::decode_string(code_ptr), t0, payload_out);
}

void note_array_param(const std::string &name, const rs::DecodedParam &d) {
  const std::string key = (d.array_elements.empty() ? std::string("empty") : d.array_elements) +
                          " x" + std::to_string(d.array_n) + " -> " +
                          (d.array_form ? d.array_type : std::string("param-type"));
  std::lock_guard<std::mutex> lock(g_array_params_mutex);
  ++g_array_params[name][key];
}
}  // namespace

namespace hooks_impl {

// canvas2d: the global shader parameter calls (render-stream.md "Canvas 2D"). The hooks are
// installed only with GRC_CANVAS2D and record from load on, also while disarmed, so none of this is
// gated on a stream. The engine has checked nothing when a call reaches here: a set of an
// undeclared name, say, is recorded although the engine refuses it.
//
// `armed` is true only in an invocation that disarm waits for (an admitted OffmainGuard). Any other
// records the table of globals, which lives from load to exit, and nothing of an arm: no log line
// and no adoption. The next arm adopts the textures that samplers name.
void record_global_shader_call(rs::GlobalShaderCall call, const void *name, int32_t type,
                               const void *value, bool armed) {
  rs::GlobalShaderRecord record;
  record.call = call;
  record.name = rs::decode_string_name(name);
  record.type = type;
  if (call != rs::GlobalShaderCall::Remove) {
    // Before either lock: an Object's get_rid() may call the RenderingServer.
    record.value = rs::read_global_value(value);
  }
  if (record.value.kind == rs::GlobalValue::Kind::Object && record.value.rid != 0) {
    // A texture loaded before the capture has only its Object to prove it 2D.
    GDExtensionTypeFromVariantConstructorFunc to_object =
        g_iface.get_variant_to_type_constructor == nullptr
            ? nullptr
            : g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT);
    if (to_object != nullptr) {
      void *object = nullptr;
      to_object(&object, const_cast<void *>(value));
      rs::prove_global_texture(object, record.value.rid);
    }
  }
  if (armed && log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    resources().global_shader_parameter(tap_context(), record);
  }
  rs::mirror_instance().global_shader_call(record);
  // canvas2d: a sampler global's texture is adopted like one a material names (G8r). A call on the
  // override can show the value under it.
  if (armed && (record.value.rid != 0 || call == rs::GlobalShaderCall::SetOverride)) {
    rs::materialize_global_texture(record.name);
  }
}

// The hook log classifies the value without recording the decoded value itself.
rs::MaterialParamCopy describe_material_param(const rs::DecodedParam &decoded, uint64_t decode_ns) {
  rs::MaterialParamCopy copy;
  copy.type = decoded.type;
  copy.n = decoded.n;
  copy.decode_ns = static_cast<int64_t>(decode_ns);
  if (decoded.status == "ok") {
    copy.outcome = "applied";
  } else if (decoded.type == "object") {
    copy.outcome = "rejected";
  } else {
    copy.outcome = "unknown";
  }
  return copy;
}

rs::MaterialParamCopy decode_material_param(const void *value_ptr, rs::DecodedParam *decoded_out) {
  const uint64_t t0 = now_ns();
  rs::DecodedParam decoded = rs::decode_variant(value_ptr);
  const auto copy = describe_material_param(decoded, now_ns() - t0);
  *decoded_out = std::move(decoded);
  return copy;
}
}  // namespace hooks_impl

namespace {

RID hook_shader_create_from_code(void *self, const void *code, const void *path_hint) {
  OffmainGuard inflight;

  if (internal_work()) {  // The capture's temporary Shader needs only a valid empty server RID.
    RID made{};
    if (!g_omitted[kShaderCreate]) {
      made = original<FnCreate>(kShaderCreate)(self);
    } else {
      // Older calibrations omit this optional hook, so the bind dispatches the untouched
      // engine slot. Never dispatch through the bind when the create hook is installed.
      const auto bind = method_bind("RenderingServer", "shader_create", 529393457LL);
      if (bind != nullptr && g_iface.object_method_bind_ptrcall != nullptr) {
        g_iface.object_method_bind_ptrcall(bind, self, nullptr, &made);
      }
    }
    if (t_internal_code != nullptr) {
      *t_internal_code = rs::decode_string(code);
    }
    if (t_internal_rid != nullptr) {
      *t_internal_rid = made.id;
    }
    return made;
  }
  bump(kShaderCreateFromCode);
  // Held before anything reads it: `code` aliases a member of the engine's Shader, which another
  // thread's Shader::set_code can replace mid-hook. The payload and the registry then carry the
  // same whole version of the text.
  const rs::RegistryValue held = registry_held_string(code);
  const RID result =
      original<FnShaderCreateFromCode>(kShaderCreateFromCode)(self, code, path_hint);
  rs::adopt_materials_forget(result.id);
  registry_create(result.id, rs::RegistryKind::Shader);
  if (rs::registry_on() && result.id != 0) {  // LAR3: the code the server was given, by reference
    rs::registry_note_shader_code(result.id, held);
  }
  log_entry(&g_shader_creates, rids(result.id));
  if (log_active()) {
    rs::ShaderCodeInput input;
    input.copy = copy_shader_code(held != nullptr ? held.get() : code, &input.bytes);
    // Loader threads create shaders too (Q1g): one order for the mirror's and the log's ids.
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("shader_create_from_code");
    if (streaming()) {
      mirror().shader_create_from_code(result.id, input, current_frame());  // omit-op inside
      mirror().judge_shader_copy(result.id, &input.copy);  // canvas2d: known globals lift it
    }
    resources().shader_create_from_code(tap_context(), result.id, input.copy, omit);
  }
  return result;
}

void hook_shader_set_code(void *self, RID shader, const void *code) {
  OffmainGuard inflight(true, "shader-set-code");

  if (internal_work()) {  // G8m (D4)
    original<FnShaderSetCode>(kShaderSetCode)(self, shader, code);
    return;
  }
  bump(kShaderSetCode);
  const rs::RegistryValue held = registry_held_string(code);  // as in shader_create_from_code
  log_entry(&g_shader_codes, rids(shader.id));
  if (log_active()) {
    rs::ShaderCodeInput input;
    input.copy = copy_shader_code(held != nullptr ? held.get() : code, &input.bytes);
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("shader_set_code");
    if (streaming()) {
      mirror().shader_set_code(shader.id, input, current_frame());
      mirror().judge_shader_copy(shader.id, &input.copy);
    }
    resources().shader_set_code(tap_context(), shader.id, input.copy, omit);
  }
  original<FnShaderSetCode>(kShaderSetCode)(self, shader, code);
  if (rs::registry_on()) {  // LAR3: the last code wins (R5)
    rs::registry_note_shader_code(shader.id, held);
  }
  rs::adopt_materials_forget(shader.id);
}

void hook_material_set_param(void *self, RID material, const void *name, const void *value) {
  OffmainGuard inflight;

  if (internal_work()) {  // G8m: the capture's own temporary objects pass straight through
    original<FnMaterialSetParam>(kMaterialSetParam)(self, material, name, value);
    return;
  }
  bump(kMaterialSetParam);
  log_entry(&g_material_params, rids(material.id));
  std::string param_name;
  if (log_active()) {
    param_name = rs::decode_string_name(name);
    rs::DecodedParam decoded;
    const rs::MaterialParamCopy copy = decode_material_param(value, &decoded);
    if (decoded.type == "rid" && decoded.status == "ok") {
      rs::materialize_param_texture(decoded.tex_rid);  // G8r
    }
    if (decoded.type == "array") {
      note_array_param(param_name, decoded);  // PM7: counters.json captured.array_params
    }
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("material_set_param");
    if (streaming()) {
      mirror().material_set_param(material.id, param_name, decoded, current_frame());
    }
    resources().material_set_param(tap_context(), material.id, param_name, copy, omit);
  }
  original<FnMaterialSetParam>(kMaterialSetParam)(self, material, name, value);
  if (rs::registry_on()) {  // LAR3
    registry_param(material.id, name, value);
  }
  // Invalidate after forwarding: a getter between hook entry and the engine mutation must
  // not leave an old value cached after this setter completes.
  rs::adopt_materials_param_changed(material.id, name);
}

// --- calibrator 8 hooks --------------------------------

RID hook_shader_create(void *self) {
  OffmainGuard inflight;

  bump(kShaderCreate);
  const RID result = original<FnCreate>(kShaderCreate)(self);
  rs::adopt_materials_forget(result.id);
  registry_create(result.id, rs::RegistryKind::Shader);
  log_entry(&g_shader_create_calls, rids(result.id));
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("shader_create");
    if (streaming()) {
      mirror().shader_create(result.id, current_frame());
    }
    resources().shader_create(tap_context(), result.id, omit);
  }
  return result;
}

void hook_shader_set_default_texture_parameter(void *self, RID shader, const void *name,
                                               RID texture, int32_t index) {
  OffmainGuard inflight;

  bump(kShaderSetDefaultTextureParameter);
  ShaderDefaultTextureKey key;
  zero(&key);
  key.shader = shader.id;
  key.texture = texture.id;
  key.index = index;
  log_entry(&g_shader_default_textures, pod(key));
  if (log_active()) {
    const std::string param_name = rs::decode_string_name(name);
    rs::materialize(texture.id, rs::RefKind::Texture);
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("shader_set_default_texture_parameter");
    if (streaming()) {
      mirror().shader_set_default_texture_parameter(shader.id, param_name, texture.id, index,
                                                    current_frame());
    }
    resources().shader_set_default_texture_parameter(tap_context(), shader.id, param_name,
                                                      texture.id, index, omit);
  } else {
    rs::materialize(texture.id, rs::RefKind::Texture);
  }
  original<FnShaderSetDefaultTextureParameter>(kShaderSetDefaultTextureParameter)(
      self, shader, name, texture, index);
  if (rs::registry_on()) {  // LAR3
    rs::registry_note_shader_default_texture(shader.id, rs::decode_string_name(name), texture.id,
                                             index);
  }
  rs::adopt_materials_forget(shader.id);
}

RID hook_material_create(void *self) {
  OffmainGuard inflight;

  if (internal_work()) {  // G8m: the capture's own temporary objects pass straight through
    return original<FnCreate>(kMaterialCreate)(self);
  }
  bump(kMaterialCreate);
  const RID result = original<FnCreate>(kMaterialCreate)(self);
  rs::adopt_materials_forget(result.id);
  registry_create(result.id, rs::RegistryKind::Material);
  log_entry(&g_material_create_calls, rids(result.id));
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("material_create");
    if (streaming()) {
      mirror().material_create(result.id, current_frame());
    }
    resources().material_create(tap_context(), result.id, omit);
  }
  return result;
}

RID hook_material_create_from_shader(void *self, RID next_pass, int32_t priority, RID shader) {
  OffmainGuard inflight;

  if (internal_work()) {  // G8m: the capture's own temporary objects pass straight through
    return original<FnMaterialCreateFromShader>(kMaterialCreateFromShader)(self, next_pass,
                                                                            priority, shader);
  }
  bump(kMaterialCreateFromShader);
  const RID result = original<FnMaterialCreateFromShader>(kMaterialCreateFromShader)(
      self, next_pass, priority, shader);
  rs::adopt_materials_forget(result.id);
  registry_create(result.id, rs::RegistryKind::Material);
  if (rs::registry_on()) {
    rs::registry_note_material_next_pass(result.id, next_pass.id);
    rs::registry_note_material_priority(result.id, priority);
    if (shader.id != 0) {
      rs::registry_note_material_shader(result.id, shader.id);  // LAR3
    }
    rs::materialize(shader.id, rs::RefKind::Shader);  // LAR3 (R4): a registered shader the mirror does not know
  }
  MaterialShaderKey key;
  zero(&key);
  key.material = result.id;
  key.shader = shader.id;
  log_entry(&g_material_create_from_shader_calls, pod(key));
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("material_create_from_shader");
    if (streaming()) {
      mirror().material_create_from_shader(result.id, shader.id, current_frame());
    }
    resources().material_create_from_shader(tap_context(), result.id, shader.id, omit);
  }
  return result;
}

void hook_material_set_shader(void *self, RID material, RID shader) {
  OffmainGuard inflight;

  if (internal_work()) {  // G8m: the capture's own temporary objects pass straight through
    original<FnSetMaterial>(kMaterialSetShader)(self, material, shader);
    return;
  }
  bump(kMaterialSetShader);
  log_entry(&g_material_set_shaders, rids(material.id, shader.id));
  if (rs::registry_on()) {
    rs::registry_note_material_shader(material.id, shader.id);  // LAR3
    rs::materialize(shader.id, rs::RefKind::Shader);  // LAR3 (R4): a registered shader the mirror does not know
  }
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("material_set_shader");
    if (streaming()) {
      mirror().material_set_shader(material.id, shader.id, current_frame());
    }
    resources().material_set_shader(tap_context(), material.id, shader.id, omit);
  }
  original<FnSetMaterial>(kMaterialSetShader)(self, material, shader);
  rs::adopt_materials_forget(material.id);
}

// canvas_set_modulate: the colour itself is not a material parameter (Q2's "never to
// counters.json" rule does not cover it), so it is captured fully here, as canvas_item_set_
// modulate/_self_modulate already are; the hook log's own line (kind:"item-material") is
// presence-only. Since G55d the mirror keeps it as the canvas's `modulate` (D10).
void hook_set_canvas_modulate(void *self, RID canvas, const Color *color) {
  OffmainGuard inflight;

  bump(kSetCanvasModulate);
  if (color != nullptr) {
    ItemColorKey key;
    zero(&key);
    key.item = canvas.id;
    key.color = *color;
    log_entry(&g_canvas_set_modulates, pod(key));
    if (streaming()) {
      mirror().canvas_set_modulate(canvas.id, to_color(*color), current_frame());
    }
  }
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    resources().canvas_set_modulate(tap_context(), canvas.id);
  }
#endif
  original<FnSetModulate>(kSetCanvasModulate)(self, canvas, color);
}

void hook_set_use_parent_material(void *self, RID item, bool enable) {
  OffmainGuard inflight;

  bump(kSetUseParentMaterial);
  log_entry(&g_set_use_parent_materials, item_value(item, enable ? 1 : 0));
  if (streaming()) {
    mirror().set_use_parent_material(item.id, enable, current_frame());
  }
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    resources().canvas_item_set_use_parent_material(tap_context(), item.id, enable);
  }
#endif
  original<FnRidBool>(kSetUseParentMaterial)(self, item, enable);
}

void hook_set_instance_shader_parameter(void *self, RID item, const void *name,
                                        const void *value) {
  OffmainGuard inflight;

  bump(kSetInstanceShaderParameter);
  log_entry(&g_set_instance_shader_parameters, rids(item.id));
  if (
#if SCENEWIRE_DEV_PATHS
      log_active() ||
#endif
      streaming()) {
    const std::string param_name = rs::decode_string_name(name);
#if SCENEWIRE_DEV_PATHS
    const uint64_t decode_start = now_ns();
#endif
    const rs::DecodedParam decoded = rs::decode_variant(value);
#if SCENEWIRE_DEV_PATHS
    const uint64_t decode_ns = now_ns() - decode_start;
#endif
    if (decoded.type == "rid" && decoded.status == "ok") {
      rs::materialize_param_texture(decoded.tex_rid);  // G8r
    }
    if (streaming()) {
      mirror().set_instance_shader_parameter(item.id, param_name, decoded, current_frame());
    }
#if SCENEWIRE_DEV_PATHS
    if (log_active()) {
      const rs::MaterialParamCopy copy = describe_material_param(decoded, decode_ns);
      resources().canvas_item_set_instance_shader_parameter(tap_context(), item.id, param_name,
                                                             copy);
    }
#endif
  }
  original<FnMaterialSetParam>(kSetInstanceShaderParameter)(self, item, name, value);
}

void hook_global_shader_parameter_add(void *self, const void *name, int32_t type,
                                      const void *value) {
  OffmainGuard inflight;

  bump(kGlobalShaderParameterAdd);
  original<FnGlobalShaderAdd>(kGlobalShaderParameterAdd)(self, name, type, value);
  record_global_shader_call(rs::GlobalShaderCall::Add, name, type, value, !inflight.standby());
}

void hook_global_shader_parameter_remove(void *self, const void *name) {
  OffmainGuard inflight;

  bump(kGlobalShaderParameterRemove);
  original<FnGlobalShaderRemove>(kGlobalShaderParameterRemove)(self, name);
  record_global_shader_call(rs::GlobalShaderCall::Remove, name, 0, nullptr, !inflight.standby());
}

void hook_global_shader_parameter_set(void *self, const void *name, const void *value) {
  OffmainGuard inflight;

  bump(kGlobalShaderParameterSet);
  original<FnGlobalShaderSet>(kGlobalShaderParameterSet)(self, name, value);
  record_global_shader_call(rs::GlobalShaderCall::Set, name, 0, value, !inflight.standby());
}

void hook_global_shader_parameter_set_override(void *self, const void *name, const void *value) {
  OffmainGuard inflight;

  bump(kGlobalShaderParameterSetOverride);
  original<FnGlobalShaderSet>(kGlobalShaderParameterSetOverride)(self, name, value);
  record_global_shader_call(rs::GlobalShaderCall::SetOverride, name, 0, value, !inflight.standby());
}

RID hook_canvas_light_create(void *self) {
  OffmainGuard inflight;
  bump(kLightCreate);
  const RID result = original<FnCreate>(kLightCreate)(self);
  if (!inflight.standby() && streaming()) mirror().canvas_light_create(result.id, current_frame());
  return result;
}

void hook_canvas_light_set_mode(void *self, RID light, int mode) {
  OffmainGuard inflight;
  bump(kLightMode);
  if (!inflight.standby() && streaming()) {
    mirror().canvas_light_set_mode(light.id, mode, current_frame());
  }
  original<decltype(&hook_canvas_light_set_mode)>(kLightMode)(self, light, mode);
}

void hook_canvas_light_set_enabled(void *self, RID light, bool enabled) {
  OffmainGuard inflight;
  bump(kLightEnabled);
  if (!inflight.standby() && streaming()) {
    mirror().canvas_light_set_enabled(light.id, enabled, current_frame());
  }
  original<decltype(&hook_canvas_light_set_enabled)>(kLightEnabled)(self, light, enabled);
}

void hook_canvas_light_set_texture_scale(void *self, RID light, float scale) {
  OffmainGuard inflight;
  bump(kLightScale);
  if (!inflight.standby() && streaming()) {
    mirror().canvas_light_set_texture_scale(light.id, scale, current_frame());
  }
  original<decltype(&hook_canvas_light_set_texture_scale)>(kLightScale)(self, light, scale);
}

void hook_canvas_light_set_transform(void *self, RID light, const Transform2D *value) {
  OffmainGuard inflight;
  bump(kLightTransform);
  if (!inflight.standby() && streaming() && value) {
    mirror().canvas_light_set_transform(light.id, to_xform(*value), current_frame());
  }
  original<decltype(&hook_canvas_light_set_transform)>(kLightTransform)(self, light, value);
}

void hook_canvas_light_set_texture(void *self, RID light, RID texture) {
  OffmainGuard inflight;
  bump(kLightTexture);
  if (!inflight.standby() && streaming()) {
    if (mirror().knows_created_light(light.id))
      rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, 0, true);
    mirror().canvas_light_set_texture(light.id, texture.id, current_frame());
  }
  original<decltype(&hook_canvas_light_set_texture)>(kLightTexture)(self, light, texture);
}

void hook_canvas_light_set_texture_offset(void *self, RID light, const Vector2 *value) {
  OffmainGuard inflight;
  bump(kLightOffset);
  if (!inflight.standby() && streaming() && value) {
    mirror().canvas_light_set_texture_offset(light.id, value->x, value->y, current_frame());
  }
  original<decltype(&hook_canvas_light_set_texture_offset)>(kLightOffset)(self, light, value);
}

void hook_canvas_light_set_color(void *self, RID light, const Color *value) {
  OffmainGuard inflight;
  bump(kLightColor);
  if (!inflight.standby() && streaming() && value) {
    mirror().canvas_light_set_color(light.id, to_color(*value), current_frame());
  }
  original<decltype(&hook_canvas_light_set_color)>(kLightColor)(self, light, value);
}

void hook_canvas_light_set_height(void *self, RID light, float height) {
  OffmainGuard inflight;
  bump(kLightHeight);
  if (!inflight.standby() && streaming()) {
    mirror().canvas_light_set_height(light.id, height, current_frame());
  }
  original<decltype(&hook_canvas_light_set_height)>(kLightHeight)(self, light, height);
}

void hook_canvas_light_set_energy(void *self, RID light, float energy) {
  OffmainGuard inflight;
  bump(kLightEnergy);
  if (!inflight.standby() && streaming()) {
    mirror().canvas_light_set_energy(light.id, energy, current_frame());
  }
  original<decltype(&hook_canvas_light_set_energy)>(kLightEnergy)(self, light, energy);
}

void hook_canvas_light_set_z_range(void *self, RID light, int minimum, int maximum) {
  OffmainGuard inflight;
  bump(kLightZRange);
  if (!inflight.standby() && streaming()) {
    mirror().canvas_light_set_z_range(light.id, minimum, maximum, current_frame());
  }
  original<decltype(&hook_canvas_light_set_z_range)>(kLightZRange)(self, light, minimum, maximum);
}

void hook_canvas_light_set_layer_range(void *self, RID light, int minimum, int maximum) {
  OffmainGuard inflight;
  bump(kLightLayerRange);
  if (!inflight.standby() && streaming()) {
    mirror().canvas_light_set_layer_range(light.id, minimum, maximum, current_frame());
  }
  original<decltype(&hook_canvas_light_set_layer_range)>(kLightLayerRange)(self, light, minimum, maximum);
}

void hook_canvas_light_set_item_cull_mask(void *self, RID light, int mask) {
  OffmainGuard inflight;
  bump(kLightItemMask);
  if (!inflight.standby() && streaming()) {
    mirror().canvas_light_set_item_cull_mask(light.id, static_cast<std::uint32_t>(mask), current_frame());
  }
  original<decltype(&hook_canvas_light_set_item_cull_mask)>(kLightItemMask)(self, light, mask);
}

void hook_canvas_light_set_blend_mode(void *self, RID light, int blend) {
  OffmainGuard inflight;
  bump(kLightBlend);
  if (!inflight.standby() && streaming()) {
    mirror().canvas_light_set_blend_mode(light.id, blend, current_frame());
  }
  original<decltype(&hook_canvas_light_set_blend_mode)>(kLightBlend)(self, light, blend);
}

void hook_canvas_light_set_shadow_enabled(void *self, RID light, bool enabled) {
  OffmainGuard inflight;
  bump(kLightShadow);
  if (!inflight.standby() && streaming()) {
    mirror().canvas_light_set_shadow_enabled(light.id, enabled, current_frame());
  }
  original<decltype(&hook_canvas_light_set_shadow_enabled)>(kLightShadow)(self, light, enabled);
}

void hook_canvas_item_set_light_mask(void *self, RID item, int mask) {
  OffmainGuard inflight;
  bump(kItemLightMask);
  if (!inflight.standby() && streaming()) {
    mirror().canvas_item_set_light_mask(item.id, static_cast<std::uint32_t>(mask), current_frame());
  }
  original<decltype(&hook_canvas_item_set_light_mask)>(kItemLightMask)(self, item, mask);
}

void hook_canvas_light_attach_to_canvas(void *self, RID light, RID canvas) {
  OffmainGuard inflight;

  bump(kCanvasLightAttachToCanvas);
  log_entry(&g_canvas_light_attaches, rids(light.id, canvas.id));
  if (streaming()) {
    mirror().canvas_light_attach_to_canvas(light.id, canvas.id, current_frame());
  }
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    resources().canvas_light_attach_to_canvas(tap_context(), light.id, canvas.id, g_canvas2d < 3);
  }
#endif
  original<FnSetMaterial>(kCanvasLightAttachToCanvas)(self, light, canvas);
}
}  // namespace

namespace hooks_impl {

template <> void *thunk_ptr<kShaderCreateFromCode>() { return as_ptr(&AttachmentThunk<kShaderCreateFromCode, &hook_shader_create_from_code>::call); }
template <> void *thunk_ptr<kShaderSetCode>() { return as_ptr(&AttachmentThunk<kShaderSetCode, &hook_shader_set_code>::call); }
template <> void *thunk_ptr<kMaterialSetParam>() { return as_ptr(&AttachmentThunk<kMaterialSetParam, &hook_material_set_param>::call); }
template <> void *thunk_ptr<kShaderCreate>() { return as_ptr(&AttachmentThunk<kShaderCreate, &hook_shader_create>::call); }
template <> void *thunk_ptr<kShaderSetDefaultTextureParameter>() { return as_ptr(&AttachmentThunk<kShaderSetDefaultTextureParameter, &hook_shader_set_default_texture_parameter>::call); }
template <> void *thunk_ptr<kMaterialCreate>() { return as_ptr(&AttachmentThunk<kMaterialCreate, &hook_material_create>::call); }
template <> void *thunk_ptr<kMaterialCreateFromShader>() { return as_ptr(&AttachmentThunk<kMaterialCreateFromShader, &hook_material_create_from_shader>::call); }
template <> void *thunk_ptr<kMaterialSetShader>() { return as_ptr(&AttachmentThunk<kMaterialSetShader, &hook_material_set_shader>::call); }
template <> void *thunk_ptr<kSetCanvasModulate>() { return as_ptr(&AttachmentThunk<kSetCanvasModulate, &hook_set_canvas_modulate>::call); }
template <> void *thunk_ptr<kSetUseParentMaterial>() { return as_ptr(&AttachmentThunk<kSetUseParentMaterial, &hook_set_use_parent_material>::call); }
template <> void *thunk_ptr<kSetInstanceShaderParameter>() { return as_ptr(&AttachmentThunk<kSetInstanceShaderParameter, &hook_set_instance_shader_parameter>::call); }
template <> void *thunk_ptr<kLightCreate>() { return as_ptr(&AttachmentThunk<kLightCreate, &hook_canvas_light_create>::call); }
template <> void *thunk_ptr<kLightMode>() { return as_ptr(&AttachmentThunk<kLightMode, &hook_canvas_light_set_mode>::call); }
template <> void *thunk_ptr<kLightEnabled>() { return as_ptr(&AttachmentThunk<kLightEnabled, &hook_canvas_light_set_enabled>::call); }
template <> void *thunk_ptr<kLightScale>() { return as_ptr(&AttachmentThunk<kLightScale, &hook_canvas_light_set_texture_scale>::call); }
template <> void *thunk_ptr<kLightTransform>() { return as_ptr(&AttachmentThunk<kLightTransform, &hook_canvas_light_set_transform>::call); }
template <> void *thunk_ptr<kLightTexture>() { return as_ptr(&AttachmentThunk<kLightTexture, &hook_canvas_light_set_texture>::call); }
template <> void *thunk_ptr<kLightOffset>() { return as_ptr(&AttachmentThunk<kLightOffset, &hook_canvas_light_set_texture_offset>::call); }
template <> void *thunk_ptr<kLightColor>() { return as_ptr(&AttachmentThunk<kLightColor, &hook_canvas_light_set_color>::call); }
template <> void *thunk_ptr<kLightHeight>() { return as_ptr(&AttachmentThunk<kLightHeight, &hook_canvas_light_set_height>::call); }
template <> void *thunk_ptr<kLightEnergy>() { return as_ptr(&AttachmentThunk<kLightEnergy, &hook_canvas_light_set_energy>::call); }
template <> void *thunk_ptr<kLightZRange>() { return as_ptr(&AttachmentThunk<kLightZRange, &hook_canvas_light_set_z_range>::call); }
template <> void *thunk_ptr<kLightLayerRange>() { return as_ptr(&AttachmentThunk<kLightLayerRange, &hook_canvas_light_set_layer_range>::call); }
template <> void *thunk_ptr<kLightItemMask>() { return as_ptr(&AttachmentThunk<kLightItemMask, &hook_canvas_light_set_item_cull_mask>::call); }
template <> void *thunk_ptr<kLightBlend>() { return as_ptr(&AttachmentThunk<kLightBlend, &hook_canvas_light_set_blend_mode>::call); }
template <> void *thunk_ptr<kLightShadow>() { return as_ptr(&AttachmentThunk<kLightShadow, &hook_canvas_light_set_shadow_enabled>::call); }
template <> void *thunk_ptr<kItemLightMask>() { return as_ptr(&AttachmentThunk<kItemLightMask, &hook_canvas_item_set_light_mask>::call); }
template <> void *thunk_ptr<kCanvasLightAttachToCanvas>() { return as_ptr(&AttachmentThunk<kCanvasLightAttachToCanvas, &hook_canvas_light_attach_to_canvas>::call); }
template <> void *thunk_ptr<kGlobalShaderParameterAdd>() { return as_ptr(&AttachmentThunk<kGlobalShaderParameterAdd, &hook_global_shader_parameter_add>::call); }
template <> void *thunk_ptr<kGlobalShaderParameterRemove>() { return as_ptr(&AttachmentThunk<kGlobalShaderParameterRemove, &hook_global_shader_parameter_remove>::call); }
template <> void *thunk_ptr<kGlobalShaderParameterSet>() { return as_ptr(&AttachmentThunk<kGlobalShaderParameterSet, &hook_global_shader_parameter_set>::call); }
template <> void *thunk_ptr<kGlobalShaderParameterSetOverride>() { return as_ptr(&AttachmentThunk<kGlobalShaderParameterSetOverride, &hook_global_shader_parameter_set_override>::call); }
}  // namespace hooks_impl

}  // namespace grc
