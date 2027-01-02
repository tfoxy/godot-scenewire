#include "rs_capture_gd.h"
#include "iface.h"
#include "abi.h"
#include <cstring>
#include <memory>
#include <utility>

namespace grc::rs::capture {
namespace {
constexpr auto kDictionary = GDEXTENSION_VARIANT_TYPE_DICTIONARY;
constexpr auto kInt = GDEXTENSION_VARIANT_TYPE_INT;
constexpr auto kString = GDEXTENSION_VARIANT_TYPE_STRING;
constexpr auto kArray = GDEXTENSION_VARIANT_TYPE_ARRAY;
constexpr auto kBool = GDEXTENSION_VARIANT_TYPE_BOOL;
constexpr auto kFloat = GDEXTENSION_VARIANT_TYPE_FLOAT;
constexpr auto kObject = GDEXTENSION_VARIANT_TYPE_OBJECT;
constexpr auto kRect2 = GDEXTENSION_VARIANT_TYPE_RECT2;
constexpr auto kCallable = GDEXTENSION_VARIANT_TYPE_CALLABLE;
constexpr auto kTransform3D = GDEXTENSION_VARIANT_TYPE_TRANSFORM3D;
constexpr auto kPackedByteArray = GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY;
// Engine and Object method hashes from Godot 4.5.1's extension API dump.
constexpr std::int64_t kRegisterSingleton = 965313290LL;
constexpr std::int64_t kUnregisterSingleton = 3304788590LL;
constexpr std::int64_t kEmitSignal = 4047867050LL;
constexpr const char *kClass = "RenderStreamCapture";
struct alignas(8) Variant { std::uint8_t data[24]; };
struct Fns {
  GDExtensionInterfaceClassdbRegisterExtensionClass4 register_class;
  GDExtensionInterfaceClassdbRegisterExtensionClassMethod register_method;
  GDExtensionInterfaceClassdbRegisterExtensionClassSignal register_signal;
  GDExtensionInterfaceClassdbUnregisterExtensionClass unregister_class;
  GDExtensionInterfaceObjectSetInstance set_instance;
  GDExtensionInterfaceVariantGetType type;
  GDExtensionInterfaceVariantIterInit iter_init;
  GDExtensionInterfaceVariantIterNext iter_next;
  GDExtensionInterfaceVariantIterGet iter_get;
  GDExtensionInterfaceVariantGetKeyed get;
  GDExtensionInterfaceVariantSetKeyed set;
  GDExtensionInterfaceVariantConstruct construct;
  GDExtensionInterfaceVariantCall call;
  GDExtensionInterfaceStringNewWithUtf8CharsAndLen2 string_new;
  GDExtensionInterfacePackedByteArrayOperatorIndexConst bytes_at;  // rigid3d only
  GDExtensionVariantFromTypeConstructorFunc from[GDEXTENSION_VARIANT_TYPE_VARIANT_MAX]{};
  GDExtensionTypeFromVariantConstructorFunc to[GDEXTENSION_VARIANT_TYPE_VARIANT_MAX]{};
  GDExtensionPtrDestructor destroy[GDEXTENSION_VARIANT_TYPE_VARIANT_MAX]{};
  GDExtensionMethodBindPtr reg = nullptr, unreg = nullptr, emit = nullptr;
} f;
Invoke g_invoke;
TweenInvoke g_tween_invoke;
TweenEnabled g_tween_enabled;
FlipbookBegin g_flipbook_begin;
FlipbookCancel g_flipbook_cancel;
std::function<bool()> g_flipbook_enabled;
SetRigid3d g_set_rigid3d = nullptr;
bool g_registered = false;
GDExtensionObjectPtr g_object = nullptr;
bool g_singleton = false;
void (*g_node_added)(void *) = nullptr;
void (*g_tree_exiting)() = nullptr;
void (*g_process_frame)() = nullptr;
void (*g_pre_draw)() = nullptr;
std::uint64_t g_suppressed_signals = 0;
struct Var {
  Variant v;
  Var() { GDExtensionCallError e{}; f.construct(GDEXTENSION_VARIANT_TYPE_NIL, &v, nullptr, 0, &e); }
  ~Var() { g_iface.variant_destroy(&v); }
  Var(const Var &) = delete;
  Var &operator=(const Var &) = delete;
};
std::string read_string(GDExtensionConstVariantPtr v, GDExtensionInt limit = -1) {
  void *s = nullptr;
  f.to[kString](&s, const_cast<void *>(v));
  const auto n = g_iface.string_to_utf8_chars(&s, nullptr, 0);
  if (limit >= 0 && n > limit) {
    f.destroy[kString](&s);
    return {};
  }
  std::string out(static_cast<std::size_t>(n), '\0');
  if (n) g_iface.string_to_utf8_chars(&s, out.data(), n);
  f.destroy[kString](&s);
  return out;
}
void write(const Value &value, GDExtensionVariantPtr out) {
  // The caller supplies an empty Variant slot.
  if (auto p = std::get_if<std::int64_t>(&value.data)) f.from[kInt](out, const_cast<std::int64_t *>(p));
  else if (auto p = std::get_if<bool>(&value.data)) {
    GDExtensionBool b = *p; f.from[kBool](out, &b);
  } else if (auto p = std::get_if<double>(&value.data)) f.from[kFloat](out, const_cast<double *>(p));
  else if (auto p = std::get_if<std::string>(&value.data)) {
    void *s = nullptr; f.string_new(&s, p->data(), p->size());
    f.from[kString](out, &s); f.destroy[kString](&s);
  } else if (auto p = std::get_if<Value::Object>(&value.data)) {
    GDExtensionCallError e{}; f.construct(kDictionary, out, nullptr, 0, &e);
    for (const auto &[key, v] : *p) {
      Var k, val; write(key, &k.v); write(v, &val.v);
      GDExtensionBool valid = false; f.set(out, &k.v, &val.v, &valid);
    }
  } else if (auto p = std::get_if<Value::Array>(&value.data)) {
    GDExtensionCallError e{}; f.construct(kArray, out, nullptr, 0, &e);
    StringName append("append");
    for (const auto &v : *p) {
      Var val, ret; write(v, &val.v); const void *args[] = {&val.v};
      f.call(out, append.ptr(), args, 1, &ret.v, &e);
    }
  }
}
Value::Object options(GDExtensionConstVariantPtr v) {
  Value::Object out;
  Var it; GDExtensionBool valid = false;
  for (bool more = f.iter_init(v, &it.v, &valid); more && valid;
       more = f.iter_next(v, &it.v, &valid)) {
    Var key, val; f.iter_get(v, &it.v, &key.v, &valid);
    if (!valid) break;
    // A non-string key is invalid rather than silently ignored or coerced.
    if (f.type(&key.v) != kString) { out["<non-string-key>"] = {}; continue; }
    f.get(v, &key.v, &val.v, &valid);
    Value result;
    const auto type = f.type(&val.v);
    if (type == kString) result = read_string(&val.v);
    else if (type == kInt) {
      std::int64_t n = 0; f.to[kInt](&n, &val.v); result = n;
    } else if (type == kBool) {
      GDExtensionBool b = false; f.to[kBool](&b, &val.v); result = b != 0;
    } else if (type == kFloat) {
      double n = 0; f.to[kFloat](&n, &val.v); result = n;
    }
    out[read_string(&key.v)] = std::move(result);
  }
  return out;
}
// Only the outer dictionary, steps array and step dictionaries need traversal. Unsupported
// nested objects become nil, preventing cycles in producer input from recursing forever.
tweens::Value tween_value(GDExtensionConstVariantPtr v, int depth = 0) {
  const auto type = f.type(v);
  if (type == kString || type == GDEXTENSION_VARIANT_TYPE_STRING_NAME) return read_string(v);
  if (type == kInt) { std::int64_t n=0; f.to[kInt](&n,const_cast<void *>(v)); return n; }
  if (type == kFloat) { double n=0; f.to[kFloat](&n,const_cast<void *>(v)); return n; }
  if (type == GDEXTENSION_VARIANT_TYPE_VECTOR2) {
    grc::Vector2 n{}; f.to[type](&n,const_cast<void *>(v)); return tweens::Vector2{n.x,n.y};
  }
  if (type == GDEXTENSION_VARIANT_TYPE_VECTOR3) {
    grc::Vector3 n{}; f.to[type](&n,const_cast<void *>(v)); return tweens::Vector3{n.x,n.y,n.z};
  }
  if (type == GDEXTENSION_VARIANT_TYPE_VECTOR4) {
    grc::Vector4 n{}; f.to[type](&n,const_cast<void *>(v)); return tweens::Vector4{n.x,n.y,n.z,n.w};
  }
  if (type == GDEXTENSION_VARIANT_TYPE_COLOR) {
    grc::Color n{}; f.to[type](&n,const_cast<void *>(v)); return tweens::Color{n.r,n.g,n.b,n.a};
  }
  if (depth > 2) return {};
  if (type == kDictionary) {
    tweens::Value::Object out;
    Var it; GDExtensionBool valid=false;
    for(bool more=f.iter_init(v,&it.v,&valid);more && valid;more=f.iter_next(v,&it.v,&valid)) {
      Var key,val; f.iter_get(v,&it.v,&key.v,&valid);
      if (!valid) break;
      if (f.type(&key.v)!=kString) { out["<non-string-key>"]={}; continue; }
      f.get(v,&key.v,&val.v,&valid);
      out[read_string(&key.v)]=tween_value(&val.v,depth+1);
    }
    return out;
  }
  if (type == kArray) {
    tweens::Value::Array out;
    Var it; GDExtensionBool valid=false;
    for(bool more=f.iter_init(v,&it.v,&valid);more && valid;more=f.iter_next(v,&it.v,&valid)) {
      Var val; f.iter_get(v,&it.v,&val.v,&valid);
      if (!valid) break;
      out.push_back(tween_value(&val.v,depth+1));
    }
    return out;
  }
  return {};
}
std::optional<flipbooks::FrameRequest> read_flipbook_frame(GDExtensionConstVariantPtr value) {
  flipbooks::FrameRequest frame;
  if (f.type(value) == kObject) {
    f.to[kObject](&frame.texture, const_cast<void *>(value));
  } else if (f.type(value) == kDictionary) {
    Var it;
    GDExtensionBool valid = false;
    for (bool more = f.iter_init(value, &it.v, &valid); more && valid;
         more = f.iter_next(value, &it.v, &valid)) {
      Var key, arg;
      f.iter_get(value, &it.v, &key.v, &valid);
      if (!valid || f.type(&key.v) != kString) return {};
      const auto name = read_string(&key.v);
      f.get(value, &key.v, &arg.v, &valid);
      if (!valid) return {};
      if (name == "texture" && f.type(&arg.v) == kObject) {
        f.to[kObject](&frame.texture, &arg.v);
      } else if (name == "rect" && f.type(&arg.v) == kRect2) {
        grc::Rect2 rect{};
        f.to[kRect2](&rect, &arg.v);
        frame.destination = rs2::Rect4{rect.position.x, rect.position.y, rect.size.x, rect.size.y};
      } else {
        return {};
      }
    }
    if (!valid || !frame.destination) return {};
  }
  if (!frame.texture) return {};
  return frame;
}

std::optional<flipbooks::Request> read_flipbook(GDExtensionConstVariantPtr value) {
  if (!value || f.type(value) != kDictionary) return {};
  flipbooks::Request request;
  unsigned fields = 0;
  Var it;
  GDExtensionBool valid = false;
  for (bool more = f.iter_init(value, &it.v, &valid); more && valid;
       more = f.iter_next(value, &it.v, &valid)) {
    Var key, arg;
    f.iter_get(value, &it.v, &key.v, &valid);
    if (!valid || f.type(&key.v) != kString) return {};
    const auto name = read_string(&key.v);
    f.get(value, &key.v, &arg.v, &valid);
    if (!valid) return {};
    const auto type = f.type(&arg.v);
    if (name == "flipbook_id" && type == kInt) {
      f.to[kInt](&request.id, &arg.v);
      fields |= 1;
    } else if (name == "object_id" && type == kInt) {
      std::int64_t object = 0;
      f.to[kInt](&object, &arg.v);
      request.object = static_cast<std::uint64_t>(object);
      fields |= 2;
    } else if (name == "fps" && (type == kFloat || type == kInt)) {
      if (type == kFloat) f.to[kFloat](&request.fps, &arg.v);
      else {
        std::int64_t fps = 0;
        f.to[kInt](&fps, &arg.v);
        request.fps = static_cast<double>(fps);
      }
      fields |= 4;
    } else if (name == "loop" && type == kBool) {
      GDExtensionBool loop = false;
      f.to[kBool](&loop, &arg.v);
      request.loop = loop;
      fields |= 8;
    } else if (name == "started_usec" && type == kInt) {
      std::int64_t start = 0;
      f.to[kInt](&start, &arg.v);
      if (start < 0) return {};
      request.started_us = static_cast<std::uint64_t>(start);
    } else if (name == "frames" && type == kArray) {
      Var index;
      for (bool next = f.iter_init(&arg.v, &index.v, &valid); next && valid;
           next = f.iter_next(&arg.v, &index.v, &valid)) {
        if (request.frames.size() == flipbooks::kMaxFrames) return {};
        Var frame;
        f.iter_get(&arg.v, &index.v, &frame.v, &valid);
        if (!valid) return {};
        auto parsed = read_flipbook_frame(&frame.v);
        if (!parsed) return {};
        request.frames.push_back(*parsed);
      }
      if (!valid) return {};
      fields |= 16;
    } else {
      return {};
    }
  }
  if (!valid || fields != 31) return {};
  return request;
}
void invoke_flipbook(bool cancel, GDExtensionConstVariantPtr value) {
  if (cancel && g_flipbook_cancel) {
    std::optional<std::int64_t> id;
    if (value && f.type(value) == kInt) f.to[kInt](&id.emplace(), const_cast<void *>(value));
    g_flipbook_cancel(id);
  } else if (!cancel && g_flipbook_begin) {
    g_flipbook_begin(read_flipbook(value));
  }
}
// Iteration over a Dictionary yields keys. For arrays (including packed arrays)
// it yields elements. Reject excess entries before reading their values.
template<class Visit>
bool read_bounded(GDExtensionConstVariantPtr value, std::size_t min_count,
                  std::size_t max_count, Visit visit) {
  Var it;
  GDExtensionBool valid = false;
  std::size_t count = 0;
  for (bool more = f.iter_init(value, &it.v, &valid); more && valid;
       more = f.iter_next(value, &it.v, &valid)) {
    if (count == max_count) return false;
    Var item;
    f.iter_get(value, &it.v, &item.v, &valid);
    if (!valid || !visit(count++, item.v)) return false;
  }
  return valid && count >= min_count;
}

template<class Visit>
bool read_fields(GDExtensionConstVariantPtr value, std::size_t count, Visit visit) {
  if (!value || f.type(value) != kDictionary) return false;
  return read_bounded(value, count, count, [&](std::size_t, Variant &key) {
    if (f.type(&key) != kString) return false;
    const auto name = read_string(&key, 12);  // longest key is "transparency"
    if (name.empty()) return false;
    Var arg;
    GDExtensionBool valid = false;
    f.get(value, &key, &arg.v, &valid);
    return valid && visit(name, arg.v, f.type(&arg.v));
  });
}

bool read_rigid3d_mesh(Variant &value, rigid3d::Mesh &mesh) {
  return read_fields(&value, 4, [&](const std::string &name, Variant &arg, GDExtensionVariantType type) {
    if (name == "transform" && type == kTransform3D) {
      f.to[type](mesh.pose.data(), &arg);
    } else if (name == "vertices" && type == GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR3_ARRAY) {
      return read_bounded(&arg, 4, 4, [&](std::size_t i, Variant &vertex) {
        if (f.type(&vertex) != GDEXTENSION_VARIANT_TYPE_VECTOR3) return false;
        f.to[GDEXTENSION_VARIANT_TYPE_VECTOR3](mesh.vertices.data() + 3 * i, &vertex);
        return true;
      });
    } else if (name == "indices" && type == GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY) {
      return read_bounded(&arg, 6, 6, [&](std::size_t i, Variant &index) {
        if (f.type(&index) != kInt) return false;
        std::int64_t n = 0;
        f.to[kInt](&n, &index);
        if (n < 0 || n >= 4) return false;
        mesh.indices[i] = static_cast<std::uint8_t>(n);
        return true;
      });
    } else if (name == "color" && type == GDEXTENSION_VARIANT_TYPE_COLOR) {
      grc::Color color{};
      f.to[type](&color, &arg);
      if (color.a != 1 || color.g != 0) return false;
      if (color.r == 1 && color.b == 0) mesh.color = 1;
      else if (color.r == 0 && color.b == 1) mesh.color = 2;
      else return false;
    } else return false;
    return true;
  });
}

// The float keys fov, near and far, the same for both versions.
template<class View>
bool read_rigid3d_clip(const std::string &name, Variant &arg, View &view) {
  double n = 0;
  f.to[kFloat](&n, &arg);
  if (!(n > 0 && n <= 90)) return false;
  if (name == "fov") view.fov = static_cast<float>(n);
  else if (name == "near") view.near_clip = static_cast<float>(n);
  else if (name == "far") view.far_clip = static_cast<float>(n);
  else return false;
  return true;
}

std::optional<rigid3d::View> read_rigid3d(GDExtensionConstVariantPtr value) {
  rigid3d::View view;
  const bool ok = read_fields(value, 5, [&](const std::string &name, Variant &arg, GDExtensionVariantType type) {
    if (name == "camera" && type == kTransform3D) {
      // The single-precision Godot ABI stores three basis rows then origin.
      f.to[type](view.camera.data(), &arg);
    } else if (name == "meshes" && type == kArray) {
      return read_bounded(&arg, 0, view.meshes.size(), [&](std::size_t i, Variant &mesh) {
        view.count = i + 1;
        return read_rigid3d_mesh(mesh, view.meshes[i]);
      });
    } else if (type == kFloat) {
      return read_rigid3d_clip(name, arg, view);
    } else return false;
    return true;
  });
  if (!ok) return {};
  return view;
}

// The version 3 dictionary. Types and lengths are checked here, before values are read; the
// rules between the lists, and the payload rules, are rigid3d::materials::register_world's.
bool read_int(Variant &arg, GDExtensionVariantType type, std::int64_t &out) {
  if (type != kInt) return false;
  f.to[kInt](&out, &arg);
  return true;
}

// Reads the packed array itself: an iteration would visit up to 262144 Variants.
bool read_bytes(Variant &value, std::size_t max_bytes, std::vector<std::uint8_t> &out) {
  StringName size_method("size");
  Var size;
  GDExtensionCallError error{};
  f.call(&value, size_method.ptr(), nullptr, 0, &size.v, &error);
  std::int64_t n = 0;
  if (error.error != GDEXTENSION_CALL_OK || !read_int(size.v, f.type(&size.v), n) || n < 0 ||
      static_cast<std::uint64_t>(n) > max_bytes) return false;
  out.clear();
  if (!n) return true;
  alignas(8) unsigned char packed[16];  // A PackedByteArray, constructed by the conversion.
  f.to[kPackedByteArray](packed, &value);
  const std::uint8_t *data = f.bytes_at(packed, 0);
  out.assign(data, data + n);
  f.destroy[kPackedByteArray](packed);
  return true;
}

bool read_materials_mesh(Variant &value, rigid3d::materials::MeshData &mesh) {
  namespace m = rigid3d::materials;
  return read_fields(&value, 3, [&](const std::string &name, Variant &arg, GDExtensionVariantType type) {
    if (name == "vertices" && type == GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR3_ARRAY) {
      return read_bounded(&arg, 0, m::kMaxVertices, [&](std::size_t, Variant &vertex) {
        if (f.type(&vertex) != GDEXTENSION_VARIANT_TYPE_VECTOR3) return false;
        f.to[GDEXTENSION_VARIANT_TYPE_VECTOR3](mesh.vertices.emplace_back().data(), &vertex);
        return true;
      });
    } else if (name == "uvs" && type == GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR2_ARRAY) {
      return read_bounded(&arg, 0, m::kMaxVertices, [&](std::size_t, Variant &uv) {
        if (f.type(&uv) != GDEXTENSION_VARIANT_TYPE_VECTOR2) return false;
        f.to[GDEXTENSION_VARIANT_TYPE_VECTOR2](mesh.uvs.emplace_back().data(), &uv);
        return true;
      });
    } else if (name == "indices" && type == GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY) {
      return read_bounded(&arg, 0, m::kMaxIndices, [&](std::size_t, Variant &index) {
        std::int64_t n = 0;
        if (!read_int(index, f.type(&index), n) || n < 0) return false;
        mesh.indices.push_back(static_cast<std::uint32_t>(n));
        return true;
      });
    }
    return false;
  });
}

bool read_materials_texture(Variant &value, rigid3d::materials::TextureData &texture,
                            std::uint32_t side = rigid3d::materials::kMaxSide) {
  return read_fields(&value, 3, [&](const std::string &name, Variant &arg, GDExtensionVariantType type) {
    if (name == "data" && type == kPackedByteArray) {
      return read_bytes(arg, std::size_t{4} * side * side, texture.data);
    }
    std::int64_t n = 0;
    if (!read_int(arg, type, n) || n < 1 || n > side) return false;
    if (name == "width") texture.width = static_cast<std::uint32_t>(n);
    else if (name == "height") texture.height = static_cast<std::uint32_t>(n);
    else return false;
    return true;
  });
}

bool read_materials_object(Variant &value, rigid3d::materials::ObjectData &object) {
  return read_fields(&value, 4, [&](const std::string &name, Variant &arg, GDExtensionVariantType type) {
    if (name == "transform" && type == kTransform3D) {
      f.to[type](object.pose.data(), &arg);
    } else if (name == "mesh") {
      return read_int(arg, type, object.mesh);
    } else if (name == "texture") {
      return read_int(arg, type, object.texture);
    } else if (name == "color" && type == GDEXTENSION_VARIANT_TYPE_COLOR) {
      grc::Color color{};
      f.to[type](&color, &arg);
      object.color = {color.r, color.g, color.b, color.a};
    } else return false;
    return true;
  });
}

std::optional<rigid3d::materials::ViewData> read_rigid3d_materials(GDExtensionConstVariantPtr value) {
  namespace m = rigid3d::materials;
  m::ViewData view;
  const bool ok = read_fields(value, 7, [&](const std::string &name, Variant &arg, GDExtensionVariantType type) {
    if (name == "camera" && type == kTransform3D) {
      f.to[type](view.camera.data(), &arg);
    } else if (name == "meshes" && type == kArray) {
      return read_bounded(&arg, 0, m::kMaxMeshes, [&](std::size_t, Variant &mesh) {
        return read_materials_mesh(mesh, view.meshes.emplace_back());
      });
    } else if (name == "textures" && type == kArray) {
      return read_bounded(&arg, 0, m::kMaxTextures, [&](std::size_t, Variant &texture) {
        return read_materials_texture(texture, view.textures.emplace_back());
      });
    } else if (name == "objects" && type == kArray) {
      return read_bounded(&arg, 0, m::kMaxObjects, [&](std::size_t, Variant &object) {
        return read_materials_object(object, view.objects.emplace_back());
      });
    } else if (type == kFloat) {
      return read_rigid3d_clip(name, arg, view);
    } else return false;
    return true;
  });
  if (!ok) return {};
  return view;
}

// Version 4. A packed array is read as its bytes, which costs one call for any length.
bool read_packed(Variant &value, GDExtensionVariantType type, std::vector<std::uint8_t> &out) {
  if (f.type(&value) != type) return false;
  StringName convert("to_byte_array");
  Var bytes;
  GDExtensionCallError error{};
  f.call(&value, convert.ptr(), nullptr, 0, &bytes.v, &error);
  return error.error == GDEXTENSION_CALL_OK && f.type(&bytes.v) == kPackedByteArray &&
         read_bytes(bytes.v, UINT32_MAX, out);
}

std::optional<std::vector<rigid3d::scene::Surface>> read_scene_mesh(GDExtensionConstVariantPtr value) {
  std::vector<rigid3d::scene::Surface> surfaces;
  const bool ok = read_fields(value, 1, [&](const std::string &key, Variant &list, GDExtensionVariantType type) {
    if (key != "surfaces" || type != kArray) return false;
    return read_bounded(&list, 1, rigid3d::scene::kMaxSurfaces, [&](std::size_t, Variant &item) {
      auto &surface = surfaces.emplace_back();
      return read_fields(&item, 3, [&](const std::string &name, Variant &arg, GDExtensionVariantType) {
        if (name == "vertices") return read_packed(arg, GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR3_ARRAY, surface.positions);
        if (name == "uvs") return read_packed(arg, GDEXTENSION_VARIANT_TYPE_PACKED_VECTOR2_ARRAY, surface.uvs);
        if (name == "indices") return read_packed(arg, GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY, surface.indices);
        return false;
      });
    });
  });
  if (!ok) return {};
  return surfaces;
}

std::optional<rigid3d::materials::TextureData> read_scene_texture(GDExtensionConstVariantPtr value) {
  rigid3d::materials::TextureData texture;
  if (!value || !read_materials_texture(*static_cast<Variant *>(const_cast<void *>(value)), texture,
                              rigid3d::scene::kMaxSide)) return {};
  return texture;
}

bool read_scene_material(Variant &value, rigid3d::scene::Material &material) {
  const auto vector2 = [](Variant &arg, GDExtensionVariantType type, std::array<float, 2> &out) {
    if (type != GDEXTENSION_VARIANT_TYPE_VECTOR2) return false;
    f.to[type](out.data(), &arg);
    return true;
  };
  return read_fields(&value, 9, [&](const std::string &name, Variant &arg, GDExtensionVariantType type) {
    if (name == "color" && type == GDEXTENSION_VARIANT_TYPE_COLOR) {
      f.to[type](material.color.data(), &arg);
    } else if (name == "cutoff" && type == kFloat) {
      double limit = 0;
      f.to[type](&limit, &arg);
      material.cutoff = static_cast<float>(limit);
    } else if ((name == "two_sided" || name == "repeat") && type == kBool) {
      GDExtensionBool on = false;
      f.to[type](&on, &arg);
      (name == "repeat" ? material.repeat : material.two_sided) = on;
    } else if (name == "uv_offset") return vector2(arg, type, material.uv_offset);
    else if (name == "uv_scale") return vector2(arg, type, material.uv_scale);
    else if (name == "texture") return read_int(arg, type, material.texture);
    else if (name == "sampling") return read_int(arg, type, material.sampling);
    else if (name == "transparency") return read_int(arg, type, material.transparency);
    else return false;
    return true;
  });
}

bool read_scene_object(Variant &value, rigid3d::scene::Object &object) {
  return read_fields(&value, 4, [&](const std::string &name, Variant &arg, GDExtensionVariantType type) {
    if (name == "number") return read_int(arg, type, object.number);
    if (name == "mesh") return read_int(arg, type, object.mesh);
    if (name == "transform" && type == kTransform3D) {
      f.to[type](object.pose.data(), &arg);
      return true;
    }
    if (name != "materials" || type != kArray) return false;
    return read_bounded(&arg, 1, rigid3d::scene::kMaxSurfaces, [&](std::size_t, Variant &index) {
      return read_int(index, f.type(&index), object.materials.emplace_back());
    });
  });
}

std::optional<rigid3d::scene::View> read_scene_view(GDExtensionConstVariantPtr value) {
  namespace s = rigid3d::scene;
  s::View view;
  const bool ok = read_fields(value, 6, [&](const std::string &name, Variant &arg, GDExtensionVariantType type) {
    if (name == "camera" && type == kTransform3D) {
      f.to[type](view.camera.data(), &arg);
    } else if (name == "materials" && type == kArray) {
      // The block holds the materials in use, so more than its limit may be listed.
      return read_bounded(&arg, 0, 65535, [&](std::size_t, Variant &material) {
        return read_scene_material(material, view.materials.emplace_back());
      });
    } else if (name == "objects" && type == kArray) {
      return read_bounded(&arg, 0, s::kMaxObjects, [&](std::size_t, Variant &object) {
        return read_scene_object(object, view.objects.emplace_back());
      });
    } else if (type == kFloat && (name == "fov" || name == "near" || name == "far")) {
      f.to[type](name == "fov" ? &view.fov : name == "near" ? &view.near_clip : &view.far_clip, &arg);
    } else return false;
    return true;
  });
  if (!ok) return {};
  return view;
}

// Every reader of one method's argument. The host calls the one its version and method need.
ReadRigid3d rigid3d_readers(GDExtensionConstVariantPtr value) {
  return {[=] { return read_rigid3d(value); },       [=] { return read_rigid3d_materials(value); },
          [=] { return read_scene_view(value); },    [=] { return read_scene_mesh(value); },
          [=] { return read_scene_texture(value); }, [=] {
            std::int64_t handle = 0;
            if (value && f.type(value) == kInt) f.to[kInt](&handle, const_cast<void *>(value));
            return handle;
          }};
}

struct Method {
  const char *name;
  bool state;
  bool tween = false;
  bool cancel = false;
  bool flipbook = false;
  bool report = false;  // a required Dictionary argument and no return value
  Rigid3dCall rigid3d = Rigid3dCall::None;
};
Method methods[] = {{"arm", false}, {"disarm", false}, {"detach", false}, {"attach", false}, {"state", true},
                    {"set_presentation", false}, {"prepare_texture", false}, {"set_static_texture", false}, {"tween_begin",false,true}, {"tween_cancel",false,true,true},
                    {"flipbook_begin",false,false,false,true}, {"flipbook_cancel",false,false,true,true},
                    {"mark_input_applied",false,false,false,false,true},
                    {"set_rigid3d_view",false,false,false,false,false,Rigid3dCall::View},
                    {"add_rigid3d_mesh",false,false,false,false,false,Rigid3dCall::AddMesh},
                    {"add_rigid3d_texture",false,false,false,false,false,Rigid3dCall::AddTexture},
                    {"release_rigid3d_resource",false,false,true,false,false,Rigid3dCall::Release}};
void call(void *data, GDExtensionClassInstancePtr,
          const GDExtensionConstVariantPtr *args, GDExtensionInt argc,
          GDExtensionVariantPtr ret, GDExtensionCallError *error) {
  auto &m = *static_cast<Method *>(data);
  if (m.rigid3d != Rigid3dCall::None) {
    error->error = GDEXTENSION_CALL_OK;
    write(g_set_rigid3d(m.rigid3d, rigid3d_readers(argc == 1 ? args[0] : nullptr)), ret);
    return;
  }
  if (m.report) {
    if (argc != 1) {
      error->error = argc < 1 ? GDEXTENSION_CALL_ERROR_TOO_FEW_ARGUMENTS
                              : GDEXTENSION_CALL_ERROR_TOO_MANY_ARGUMENTS;
      error->expected = 1; return;
    }
    if (f.type(args[0]) != kDictionary) {
      error->error = GDEXTENSION_CALL_ERROR_INVALID_ARGUMENT;
      error->argument = 0; error->expected = kDictionary; return;
    }
    error->error = GDEXTENSION_CALL_OK;
    GDExtensionCallError e{};
    f.construct(GDEXTENSION_VARIANT_TYPE_NIL, ret, nullptr, 0, &e);
    g_invoke(m.name, options(args[0]));
    return;
  }
  if (m.flipbook) {
    error->error = GDEXTENSION_CALL_OK;
    GDExtensionCallError e{};
    f.construct(GDEXTENSION_VARIANT_TYPE_NIL, ret, nullptr, 0, &e);
    if (g_flipbook_enabled && g_flipbook_enabled()) invoke_flipbook(m.cancel, argc == 1 ? args[0] : nullptr);
    return;
  }
  if (m.tween) {
    error->error = GDEXTENSION_CALL_OK;
    GDExtensionCallError e{};
    f.construct(GDEXTENSION_VARIANT_TYPE_NIL,ret,nullptr,0,&e);
    if (g_tween_enabled && g_tween_enabled() && g_tween_invoke) {
      g_tween_invoke(m.name,argc == 1 ? tween_value(args[0]) : tweens::Value{});
    }
    return;
  }
  if (argc < 0 || argc > (m.state ? 0 : 1)) {
    error->error = GDEXTENSION_CALL_ERROR_TOO_MANY_ARGUMENTS; return;
  }
  if (argc && f.type(args[0]) != kDictionary) {
    error->error = GDEXTENSION_CALL_ERROR_INVALID_ARGUMENT;
    error->argument = 0; error->expected = kDictionary; return;
  }
  error->error = GDEXTENSION_CALL_OK;
  write(g_invoke(m.name, argc ? options(args[0]) : Value::Object{}), ret);
}
void ptrcall(void *data, GDExtensionClassInstancePtr,
             const GDExtensionConstTypePtr *args, GDExtensionTypePtr ret) {
  auto &m = *static_cast<Method *>(data);
  if (m.rigid3d != Rigid3dCall::None) {
    // Converted only when a reader runs: off the main thread none does.
    const auto converted = [&](auto reader) {
      return [&args, &m, reader] {
        Var value;
        f.from[m.cancel ? kInt : kDictionary](&value.v, const_cast<void *>(args[0]));
        return reader(rigid3d_readers(&value.v));
      };
    };
    *static_cast<std::int64_t *>(ret) = g_set_rigid3d(
        m.rigid3d, {converted([](const ReadRigid3d &r) { return r.v1(); }),
                    converted([](const ReadRigid3d &r) { return r.v3(); }),
                    converted([](const ReadRigid3d &r) { return r.v4(); }),
                    converted([](const ReadRigid3d &r) { return r.mesh(); }),
                    converted([](const ReadRigid3d &r) { return r.texture(); }),
                    converted([](const ReadRigid3d &r) { return r.handle(); })});
    return;
  }
  if (m.report) {
    Var arg;
    f.from[kDictionary](&arg.v, const_cast<void *>(args[0]));
    g_invoke(m.name, options(&arg.v));
    return;
  }
  if (m.flipbook) {
    if (!g_flipbook_enabled || !g_flipbook_enabled()) return;
    Var value;
    f.from[m.cancel ? kInt : kDictionary](&value.v, const_cast<void *>(args[0]));
    invoke_flipbook(m.cancel, &value.v);
    return;
  }
  if (m.tween) {
    if (!g_tween_enabled || !g_tween_enabled() || !g_tween_invoke) return;
    Var value;
    f.from[m.cancel ? kInt : kDictionary](&value.v,const_cast<void *>(args[0]));
    g_tween_invoke(m.name,tween_value(&value.v));
    return;
  }
  Var arg;
  if (!m.state) f.from[kDictionary](&arg.v, const_cast<void *>(args[0]));
  Value result = g_invoke(m.name, m.state ? Value::Object{} : options(&arg.v));
  if (m.state) {
    Var value; write(result, &value.v);
    // ptrcall returns into a constructed Dictionary.
    f.destroy[kDictionary](ret); f.to[kDictionary](ret, &value.v);
  } else *static_cast<std::int64_t *>(ret) = std::get<std::int64_t>(result.data);
}
GDExtensionObjectPtr create(void *, GDExtensionBool) {
  StringName parent("Object"), cls(kClass);
  auto object = g_iface.classdb_construct_object2(parent.ptr());
  f.set_instance(object, cls.ptr(), object);
  return object;
}
void free_instance(void *, GDExtensionClassInstancePtr) {}
struct Prop {
  StringName name, cls;
  void *hint = nullptr;
  GDExtensionPropertyInfo info{};
  Prop(GDExtensionVariantType type, const char *text) : name(text), cls("") {
    f.string_new(&hint, "", 0);
    info.type = type; info.name = const_cast<void *>(name.ptr());
    info.class_name = const_cast<void *>(cls.ptr()); info.hint_string = &hint; info.usage = 6;
  }
  ~Prop() { f.destroy[kString](&hint); }
};
template<class T> void resolve(const char *name, T *ptr, std::string *missing) {
  *ptr = reinterpret_cast<T>(g_iface.get_proc_address(name));
  if (!*ptr && missing->empty()) *missing = name;
}
void emit_deferred(void *, const GDExtensionConstVariantPtr *args, GDExtensionInt argc,
                   GDExtensionVariantPtr, GDExtensionCallError *error) {
  *error = {};
  // Godot can flush its queue during shutdown, after the scene root is gone.
  if (g_root_finalized || !g_object) {
    if (g_iface.object_callbacks) ++g_suppressed_signals;
    return;
  }
  Var ret;
  g_iface.object_method_bind_call(f.emit, g_object, args, argc, &ret.v, error);
}
}  // namespace
bool gd_capture_register(Invoke invoke, bool singleton, std::string *why,
                         TweenInvoke tween_invoke, TweenEnabled tween_enabled,
                         FlipbookBegin flipbook_begin, FlipbookCancel flipbook_cancel,
                         std::function<bool()> flipbook_enabled, SetRigid3d set_rigid3d,
                         int rigid3d_version) {
  if (g_registered) return true;
  if (!g_iface.get_proc_address || !g_iface.library ||
      !g_iface.variant_destroy || !g_iface.get_variant_from_type_constructor ||
      !g_iface.get_variant_to_type_constructor || !g_iface.variant_get_ptr_destructor ||
      !g_iface.classdb_construct_object2 || !g_iface.object_destroy ||
      !g_iface.object_method_bind_call || !g_iface.object_method_bind_ptrcall ||
      !g_iface.string_to_utf8_chars || !g_iface.string_name_new_with_latin1_chars ||
      !g_iface.global_get_singleton || !g_iface.classdb_get_method_bind) {
    *why = "capture-class-unavailable: incomplete interface";
    return false;
  }
  std::string missing;
  resolve("classdb_register_extension_class4", &f.register_class, &missing);
  resolve("classdb_register_extension_class_method", &f.register_method, &missing);
  resolve("classdb_register_extension_class_signal", &f.register_signal, &missing);
  resolve("classdb_unregister_extension_class", &f.unregister_class, &missing);
  resolve("object_set_instance", &f.set_instance, &missing);
  resolve("variant_get_type", &f.type, &missing);
  resolve("variant_iter_init", &f.iter_init, &missing);
  resolve("variant_iter_next", &f.iter_next, &missing);
  resolve("variant_iter_get", &f.iter_get, &missing);
  resolve("variant_get_keyed", &f.get, &missing);
  resolve("variant_set_keyed", &f.set, &missing);
  resolve("variant_construct", &f.construct, &missing);
  resolve("variant_call", &f.call, &missing);
  resolve("string_new_with_utf8_chars_and_len2", &f.string_new, &missing);
  if (!missing.empty()) { *why = "capture-class-unavailable: " + missing; return false; }
  for (auto t : {kInt, kBool, kFloat, kString, kDictionary, kObject, kRect2,
                 GDEXTENSION_VARIANT_TYPE_STRING_NAME, GDEXTENSION_VARIANT_TYPE_VECTOR2,
                 GDEXTENSION_VARIANT_TYPE_VECTOR3, GDEXTENSION_VARIANT_TYPE_VECTOR4,
                 GDEXTENSION_VARIANT_TYPE_COLOR}) {
    f.from[t] = g_iface.get_variant_from_type_constructor(t);
    f.to[t] = g_iface.get_variant_to_type_constructor(t);
    if (!f.from[t] || !f.to[t]) { *why = "capture-class-unavailable: constructor"; return false; }
  }
  if (set_rigid3d) {
    f.to[kTransform3D] = g_iface.get_variant_to_type_constructor(kTransform3D);
    if (!f.to[kTransform3D]) { *why = "capture-class-unavailable: Transform3D"; return false; }
  }
  if (set_rigid3d && rigid3d_version >= 3) {  // Version 1's dictionary holds no pixel bytes.
    f.to[kPackedByteArray] = g_iface.get_variant_to_type_constructor(kPackedByteArray);
    f.destroy[kPackedByteArray] = g_iface.variant_get_ptr_destructor(kPackedByteArray);
    resolve("packed_byte_array_operator_index_const", &f.bytes_at, &missing);
    if (!f.to[kPackedByteArray] || !f.destroy[kPackedByteArray] || !missing.empty()) {
      *why = "capture-class-unavailable: PackedByteArray";
      return false;
    }
  }
  for (auto t : {kString, kDictionary}) {
    f.destroy[t] = g_iface.variant_get_ptr_destructor(t);
    if (!f.destroy[t]) { *why = "capture-class-unavailable: destructor"; return false; }
  }
  if (singleton && !g_iface.object_callbacks) {
    f.from[kCallable] = g_iface.get_variant_from_type_constructor(kCallable);
    f.destroy[kCallable] = g_iface.variant_get_ptr_destructor(kCallable);
    if (!g_iface.callable_custom_create2 || !g_iface.object_get_instance_id ||
        !f.from[kCallable] || !f.destroy[kCallable]) {
      *why = "capture-class-unavailable: deferred signal callable";
      return false;
    }
  }
  f.reg = method_bind("Engine", "register_singleton", kRegisterSingleton);
  f.unreg = method_bind("Engine", "unregister_singleton", kUnregisterSingleton);
  f.emit = method_bind("Object", "emit_signal", kEmitSignal);
  if (!f.reg || !f.unreg || !f.emit) { *why = "capture-class-unavailable: method bind"; return false; }
  g_invoke = std::move(invoke);
  g_tween_invoke = std::move(tween_invoke);
  g_tween_enabled = std::move(tween_enabled);
  g_flipbook_begin = std::move(flipbook_begin);
  g_flipbook_cancel = std::move(flipbook_cancel);
  g_flipbook_enabled = std::move(flipbook_enabled);
  g_set_rigid3d = set_rigid3d;
  StringName cls(kClass), parent("Object");
  GDExtensionClassCreationInfo4 ci{};
  ci.is_exposed = true; ci.create_instance_func = create; ci.free_instance_func = free_instance;
  f.register_class(g_iface.library, cls.ptr(), parent.ptr(), &ci);
  if (!g_iface.class_error.empty()) {
    *why = g_iface.class_error;
    return false;
  }
  if (g_iface.object_callbacks) {
    StringName name("_rs_emit_deferred");
    GDExtensionClassMethodInfo mi{};
    mi.name = const_cast<void *>(name.ptr());
    mi.method_flags = GDEXTENSION_METHOD_FLAGS_DEFAULT | GDEXTENSION_METHOD_FLAG_VARARG;
    mi.call_func = [](void *, void *, const void *const *args, GDExtensionInt argc,
                      void *ret, GDExtensionCallError *error) {
      emit_deferred(nullptr, args, argc, ret, error);
    };
    f.register_method(g_iface.library, cls.ptr(), &mi);
  }
  for (auto &m : methods) {
    if (m.rigid3d != Rigid3dCall::None && !g_set_rigid3d) continue;
    if (m.rigid3d > Rigid3dCall::View && rigid3d_version != 4) continue;
    StringName name(m.name); Prop result(m.state ? kDictionary : kInt, ""), arg(m.cancel ? kInt : kDictionary, m.cancel ? (m.rigid3d != Rigid3dCall::None ? "handle" : m.flipbook ? "flipbook_id" : "tween_id") : m.report ? "info" : "options");
    GDExtensionClassMethodInfo mi{};
    mi.name = const_cast<void *>(name.ptr()); mi.method_userdata = &m;
    mi.call_func = call; mi.ptrcall_func = ptrcall; mi.method_flags = GDEXTENSION_METHOD_FLAGS_DEFAULT;
    mi.has_return_value = !m.tween && !m.flipbook && !m.report; mi.return_value_info = &result.info;
    mi.return_value_metadata = m.state ? GDEXTENSION_METHOD_ARGUMENT_METADATA_NONE : GDEXTENSION_METHOD_ARGUMENT_METADATA_INT_IS_INT64;
    GDExtensionClassMethodArgumentMetadata meta = GDEXTENSION_METHOD_ARGUMENT_METADATA_NONE;
    Var default_arg; write(Value::Object{}, &default_arg.v);
    GDExtensionVariantPtr defaults[] = {&default_arg.v};
    if (!m.state) {
      mi.argument_count = 1; mi.arguments_info = &arg.info; mi.arguments_metadata = &meta;
      mi.default_argument_count = m.tween || m.flipbook || m.report || m.rigid3d != Rigid3dCall::None ? 0 : 1;
      mi.default_arguments = defaults;
    }
    f.register_method(g_iface.library, cls.ptr(), &mi);
  }
  for (const char *signal : {"armed", "disarmed", "arm_failed", "stream_ended", "client_connected", "client_left",
                             "texture_prepare_done", "presentation_changed",
                             "capture_sample", "capture_selected", "capture_refused"}) {
    if (!g_set_rigid3d && std::strcmp(signal, "capture_refused") == 0) continue;
    StringName name(signal);
    bool client = std::strncmp(signal, "client_", 7) == 0;
    bool reason = std::strcmp(signal, "arm_failed") == 0 || std::strcmp(signal, "stream_ended") == 0;
    Prop a(client ? kInt : reason ? kString : kDictionary, client ? "connection" : reason ? "reason" : "info");
    Prop b(std::strcmp(signal, "client_left") == 0 ? kString : kDictionary,
           std::strcmp(signal, "client_left") == 0 ? "reason" : "info");
    GDExtensionPropertyInfo props[] = {a.info, b.info};
    f.register_signal(g_iface.library, cls.ptr(), name.ptr(), props, client ? 2 : 1);
  }
  g_registered = true;
  g_singleton = singleton;
  // Without custom Callables the object also receives the engine's signals, in every mode.
  if (singleton || g_iface.object_callbacks) g_object = create(nullptr, false);
  if (singleton) {
    const void *args[] = {cls.ptr(), &g_object};
    g_iface.object_method_bind_ptrcall(f.reg, singleton_object("Engine"), args, nullptr);
  }
  return true;
}
std::uint64_t gd_capture_suppressed_signals() { return g_suppressed_signals; }

void *gd_capture_object_callbacks(void (*node_added)(void *), void (*tree_exiting)(),
                                  void (*process_frame)(), void (*pre_draw)()) {
  if (!g_object || !g_iface.object_callbacks) return nullptr;
  g_node_added = node_added;
  g_tree_exiting = tree_exiting;
  g_process_frame = process_frame;
  g_pre_draw = pre_draw;
  g_suppressed_signals = 0;
  StringName cls(kClass), added("_rs_node_added"), exiting("_rs_tree_exiting");
  Prop node(kObject, "node");
  GDExtensionClassMethodArgumentMetadata meta = GDEXTENSION_METHOD_ARGUMENT_METADATA_NONE;
  GDExtensionClassMethodInfo mi{};
  mi.name = const_cast<void *>(added.ptr());
  mi.method_flags = GDEXTENSION_METHOD_FLAGS_DEFAULT;
  mi.argument_count = 1;
  mi.arguments_info = &node.info;
  mi.arguments_metadata = &meta;
  mi.call_func = [](void *, void *self, const void *const *args, GDExtensionInt count,
                    void *, GDExtensionCallError *error) {
    *error = {};
    if (self != g_object || g_root_finalized || count != 1 || f.type(args[0]) != kObject) return;
    void *object = nullptr;
    f.to[kObject](&object, const_cast<void *>(args[0]));
    g_node_added(object);
  };
  mi.ptrcall_func = [](void *, void *self, const void *const *args, void *) {
    if (self == g_object && !g_root_finalized) g_node_added(*static_cast<void *const *>(args[0]));
  };
  f.register_method(g_iface.library, cls.ptr(), &mi);
  mi = {};
  mi.name = const_cast<void *>(exiting.ptr());
  mi.method_userdata = &g_tree_exiting;
  mi.method_flags = GDEXTENSION_METHOD_FLAGS_DEFAULT;
  using Callback = void (*)();
  mi.call_func = [](void *data, void *self, const void *const *, GDExtensionInt,
                    void *, GDExtensionCallError *error) {
    *error = {};
    if (self == g_object && !g_root_finalized) (*static_cast<Callback *>(data))();
  };
  mi.ptrcall_func = [](void *data, void *self, const void *const *, void *) {
    if (self == g_object && !g_root_finalized) (*static_cast<Callback *>(data))();
  };
  f.register_method(g_iface.library, cls.ptr(), &mi);
  StringName process("_rs_process_frame");
  mi.name = const_cast<void *>(process.ptr());
  mi.method_userdata = &g_process_frame;
  f.register_method(g_iface.library, cls.ptr(), &mi);
  StringName pre_draw_name("_rs_pre_draw");
  mi.name = const_cast<void *>(pre_draw_name.ptr());
  mi.method_userdata = &g_pre_draw;
  f.register_method(g_iface.library, cls.ptr(), &mi);
  return g_object;
}

void gd_capture_emit(const Signal &signal) {
  if (g_root_finalized || !g_object) return;
  StringName name(signal.name.c_str()); Var vname, a, b, ret;
  f.from[GDEXTENSION_VARIANT_TYPE_STRING_NAME](&vname.v, const_cast<void *>(name.ptr()));
  const void *args[] = {&vname.v, &a.v, &b.v};
  if (!signal.args.empty()) write(signal.args[0], &a.v);
  if (signal.args.size() > 1) write(signal.args[1], &b.v);
  GDExtensionCallError e{};
  const auto argc = signal.args.size() + 1;
  if (signal.name == "texture_prepare_done" || signal.name == "disarmed" ||
      signal.name == "presentation_changed") {
    // Awaiters can resume inline and submit work or release RIDs. Let Godot emit after
    // the capture frame callback returns, even for connections without CONNECT_DEFERRED.
    if (g_iface.object_callbacks) {
      // Both call_deferred and the queued method are varargs. Use Variant::call.
      StringName method("_rs_emit_deferred"), deferred("call_deferred");
      Var target, callback;
      f.from[kObject](&target.v, &g_object);
      f.from[GDEXTENSION_VARIANT_TYPE_STRING_NAME](&callback.v, const_cast<void *>(method.ptr()));
      const void *queued[] = {&callback.v, &vname.v, &a.v, &b.v};
      f.call(&target.v, deferred.ptr(), queued, argc + 1, &ret.v, &e);
      return;
    }
    alignas(8) std::uint8_t callable[16];
    GDExtensionCallableCustomInfo2 info{};
    info.token = g_iface.library;
    info.object_id = g_iface.object_get_instance_id(g_object);
    info.call_func = emit_deferred;
    g_iface.callable_custom_create2(callable, &info);
    Var target;
    f.from[kCallable](&target.v, callable);
    f.destroy[kCallable](callable);
    StringName deferred("call_deferred");
    f.call(&target.v, deferred.ptr(), args, argc, &ret.v, &e);
    return;
  }
  g_iface.object_method_bind_call(f.emit, g_object, args, argc, &ret.v, &e);
}
void gd_capture_unregister() {
  if (!g_registered) return;
  StringName cls(kClass);
  if (g_object) {
    const void *args[] = {cls.ptr()};
    if (g_singleton)
      g_iface.object_method_bind_ptrcall(f.unreg, singleton_object("Engine"), args, nullptr);
    g_iface.object_destroy(g_object); g_object = nullptr;
  }
  f.unregister_class(g_iface.library, cls.ptr()); g_registered = false; g_invoke = {};
  g_tween_invoke = {}; g_tween_enabled = {};
  g_flipbook_begin = {}; g_flipbook_cancel = {}; g_flipbook_enabled = {};
  g_set_rigid3d = nullptr;
}
}  // namespace grc::rs::capture
