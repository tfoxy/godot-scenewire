#include "rs_flipbooks_host.h"

#include "abi.h"
#include "hooks.h"
#include "iface.h"
#include "rs_mirror.h"
#include "rs_registry.h"
#include "rs_texture_worker.h"

#include <algorithm>
#include <limits>
#include <set>

namespace grc::rs::flipbooks {
namespace {
template <class T>
bool read(GDExtensionMethodBindPtr bind, void *object, T &value) {
  if (!bind || !object || !g_iface.object_method_bind_ptrcall) return false;
  g_iface.object_method_bind_ptrcall(bind, object, nullptr, &value);
  return true;
}

void *page_instance(std::uint64_t id) {
  return !g_root_finalized && g_iface.object_get_instance_from_id
      ? g_iface.object_get_instance_from_id(id) : nullptr;
}

rs2::Rect4 coordinates(const grc::Rect2 &rect) {
  return {rect.position.x, rect.position.y, rect.size.x, rect.size.y};
}
}  // namespace

std::string resolve_target(std::uint64_t object, Target &out) {
  void *node = page_instance(object);
  if (!node) return "unresolved-object";
  if (!cast_to(node, "CanvasItem")) return "non-canvas";
  static const auto bind = method_bind("CanvasItem", "get_canvas_item", 2944877500LL);
  RID rid{};
  if (!read(bind, node, rid) || !mirror_instance().flipbook_target(rid.id, &out)) {
    return "unpublished-item";
  }
  if (!out.item) return "invalid-target";
  return {};
}

std::string resolve_source(const FrameRequest &frame, Source &out) {
  void *texture = frame.texture;
  if (!cast_to(texture, "Texture2D")) return "invalid-frame";
  static const auto get_atlas = method_bind("AtlasTexture", "get_atlas", 3635182373LL);
  static const auto get_region = method_bind("AtlasTexture", "get_region", 1639390495LL);
  static const auto get_margin = method_bind("AtlasTexture", "get_margin", 1639390495LL);
  static const auto get_rid = method_bind("Resource", "get_rid", 2944877500LL);
  static const auto get_width = method_bind("Texture2D", "get_width", 3905245786LL);
  static const auto get_height = method_bind("Texture2D", "get_height", 3905245786LL);
  std::set<void *> seen;
  std::vector<AtlasRegion> layers;
  while (cast_to(texture, "AtlasTexture")) {
    RefHolder page;
    grc::Rect2 region{}, margin{};
    if (!seen.insert(texture).second ||
        !read(get_region, texture, region) || !read(get_margin, texture, margin) ||
        !page.call(get_atlas, texture) || !page.object()) {
      return "invalid-frame";
    }
    layers.push_back({coordinates(region), coordinates(margin)});
    // Each wrapper is still reachable through the caller's frame during this method call.
    texture = page.object();
  }
  // Reading a procedural texture's size or RID can create a texture in the rendering server.
  // Frame sources must already have image storage so resolving one cannot alter ordinary capture.
  if (!cast_to(texture, "ImageTexture") && !cast_to(texture, "CompressedTexture2D") &&
      !cast_to(texture, "PortableCompressedTexture2D")) {
    return "unsupported-frame-source";
  }
  std::int64_t width = 0, height = 0;
  RID rid{};
  if (!read(get_width, texture, width) || !read(get_height, texture, height) ||
      width <= 0 || height <= 0 || width > std::numeric_limits<std::int32_t>::max() ||
      height > std::numeric_limits<std::int32_t>::max() ||
      !read(get_rid, texture, rid) || !rid.id) return "invalid-frame";
  out.rid = rid.id;
  out.width = static_cast<std::int32_t>(width);
  out.height = static_cast<std::int32_t>(height);
  out.instance = g_iface.object_get_instance_id ? g_iface.object_get_instance_id(texture) : 0;
  if (!out.instance) return "invalid-frame";
  std::reverse(layers.begin(), layers.end());
  out.destination = frame.destination;
  return frame_rects(out.width, out.height, layers, out.rect, out.destination);
}

bool source_alive(const Source &source) {
  return page_instance(source.instance) != nullptr;
}

std::uint32_t texture_id(std::uint64_t rid) {
  return mirror_instance().flipbook_texture_id(rid);
}

ImageRead read_image(const Source &source) {
  void *page = page_instance(source.instance);
  if (!page) return {};
  // A retained update is authoritative on a dummy host, which can still return creation pixels.
  RegistryHoldRef held;
  RefHolder image;
  void *object = nullptr;
  if (registry_hold(source.rid, &held)) {
    object = const_cast<void *>(held.image.get());
  } else {
    static const auto get_image = method_bind("Texture2D", "get_image", 4190603485LL);
    if (image.call(get_image, page)) object = image.object();
  }
  PayloadPtr bytes;
  TextureJobPtr job;
  PayloadCopy copy = hooks_flipbook_texture_copy(object, &bytes, &job);
  ImageRead result;
  result.image = Mirror::flipbook_image(copy, std::move(bytes), source.width, source.height, 1, job != nullptr);
  if (job) {
    const auto width = source.width, height = source.height;
    result.poll = [job = std::move(job), width, height]() -> std::optional<Image> {
      if (!job->done()) return {};
      return Mirror::flipbook_image(job->actual(), job->bytes(), width, height, 2, false);
    };
  }
  return result;
}

// Bind once, before the first snapshot if necessary. The consumer owns the
// detached image. Only weak instance IDs and the original RIDs survive the call.
bool bind_static_texture(stills::Binding &binding) {
  void *node = page_instance(binding.object);
  void *material = page_instance(binding.material);
  if (!cast_to(node, "CanvasItem") || !cast_to(material, "ShaderMaterial")) return false;
  static const auto canvas = method_bind("CanvasItem", "get_canvas_item", 2944877500LL);
  static const auto get_rid = method_bind("Resource", "get_rid", 2944877500LL);
  static const auto get_shader = method_bind("ShaderMaterial", "get_shader", 2078273437LL);
  RefHolder shader;
  RID item{}, mat{}, code{};
  if (!read(canvas, node, item) || !item.id ||
      !read(get_rid, material, mat) || !mat.id ||
      !shader.call(get_shader, material) || !read(get_rid, shader.object(), code) || !code.id) return false;
  binding.item_rid = item.id;
  binding.material_rid = mat.id;
  binding.shader_rid = code.id;
  if (binding.texture) {
    void *image = page_instance(binding.texture);
    RID texture{};
    if (!cast_to(image, "ImageTexture") || !read(get_rid, image, texture) || !texture.id) return false;
    binding.texture_rid = texture.id;
  }
  return true;
}

std::optional<stills::Ids> resolve_static_texture(const stills::Binding &binding) {
  if (!page_instance(binding.object) || !page_instance(binding.material)) return {};
  auto ids = mirror_instance().static_texture_ids(binding);
  if (binding.texture && !page_instance(binding.texture)) ids.texture = 0;
  return ids;
}
}  // namespace grc::rs::flipbooks
