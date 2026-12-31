#include "rs_platform.h"
#include "rs_adopt.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_set>

#include "abi.h"
#include "hooks.h"
#include "iface.h"
#include "rs_evict.h"
#include "rs_item_meta.h"
#include "rs_mirror.h"
#include "rs_registry.h"
#include "rs_canvas_texture_resolver.h"
#include "rs_texture_release.h"
#include "rs_rid_map.h"
#include "rs_shader_payload.h"
#include "rs_texture_payload.h"
#include "rs_variant.h"

#include "rs_adopt_internal.h"

namespace grc {
namespace rs {

namespace rs_adopt_impl {
// Gather plain evidence before taking the adoption lock. Path reads and reference drops may
// call the engine, so the registry reference never survives into the stored record.
RefusalRecord refusal_record(std::uint64_t rid, const char *reason) {
  RegistryRefusalFacts facts;
  registry_refusal_facts(rid, &facts);
  RefusalRecord record;
  record.rid = rid;
  record.frame = hooks_current_frame();
  record.reason = reason;
  record.registered = facts.registered;
  if (facts.registered) {
    const auto &r = facts.record;
    record.kind = registry_kind_name(r.kind);
    record.width = r.facts.width;
    record.height = r.facts.height;
    record.format = r.facts.format;
    record.mipmaps = r.facts.mipmaps;
    record.facts_known = r.facts.known;
    record.updated = r.updated;
    record.released = r.released;
    record.edited = r.edited;
    record.held = r.held;
    record.has_path = static_cast<bool>(r.path);
    if (r.path) record.path = utf8_of(r.path.get());
  }
  record.offmain_seen = facts.offmain_seen;
  record.has_skip = facts.has_skip;
  record.last_skip = facts.last_skip;
  return record;
}

std::int64_t array_size(void *array) {
  auto &size = g_array_size;
  if (size == nullptr) {
    StringName name("size");
    size = g_iface.variant_get_ptr_builtin_method(GDEXTENSION_VARIANT_TYPE_ARRAY, name.ptr(),
                                                   3173160232LL);
  }
  std::int64_t out = 0;
  if (size != nullptr) {
    size(array, nullptr, &out, 0);
  }
  return out;
}
}  // namespace rs_adopt_impl

namespace {
// Element `i` of an Array converted to a concrete type (false when the element is not `type`).
template <typename T>
bool array_element(void *array, std::int64_t i, GDExtensionVariantType type, T *out) {
  void *variant = g_iface.array_operator_index_const(array, i);
  if (variant == nullptr || g_iface.variant_get_type(variant) != type) {
    return false;
  }
  const GDExtensionTypeFromVariantConstructorFunc ctor =
      g_iface.get_variant_to_type_constructor(type);
  if (ctor == nullptr) {
    return false;
  }
  ctor(out, variant);
  return true;
}

std::vector<std::uint64_t> rids_of_font(void *font) {
  std::vector<std::uint64_t> out;
  Builtin array(GDEXTENSION_VARIANT_TYPE_ARRAY);
  ptrcall(kFontGetRids, font, nullptr, array.ptr());
  const std::int64_t n = array_size(array.ptr());
  for (std::int64_t i = 0; i < n; ++i) {
    std::uint64_t rid = 0;
    if (array_element(array.ptr(), i, GDEXTENSION_VARIANT_TYPE_RID, &rid) && rid != 0) {
      out.push_back(rid);
    }
  }
  return out;
}
}  // namespace

namespace rs_adopt_impl {
void *text_server(RefSlot *holder) {
  void *manager = singleton_object("TextServerManager");
  if (manager == nullptr) {
    return nullptr;
  }
  ptrcall(kTsmGetPrimaryInterface, manager, nullptr, &holder->slot);
  return holder->object();
}

ImageShape shape_of(void *image) {
  ImageShape out;
  if (image == nullptr) {
    return out;
  }
  out.width = get_int(kImageGetWidth, image);
  out.height = get_int(kImageGetHeight, image);
  out.format = get_int(kImageGetFormat, image);
  out.mipmaps = get_bool(kImageHasMipmaps, image);
  out.pixels = image_bytes(image, g_iface.image_get_data
      ? image_shape_bytes(out.format, out.width, out.height, out.mipmaps) : -1);
  out.data = out.pixels.data;
  out.level0_bytes = expected_data_bytes(out.format, out.width, out.height, false);
  return out;
}
}  // namespace rs_adopt_impl

namespace {
// Sixteen entries limit indivisible listing work between frame-deadline checks.
constexpr std::uint32_t kCensusListingBatch = 16;

void census_font(std::uint64_t rid) {
  if (g_census_walk.seen.insert(rid).second) g_census_walk.fonts.push_back(rid);
}

void census_path(void *loader, const std::string &path) {
  const auto &walk = g_census_walk;
  void *font_tag = walk.font_tag, *ctex_tag = walk.ctex_tag, *canvas_tag = walk.canvas_tag;
  g_census_walk.result.paths.push_back({path, CensusKind::Unknown});
  auto &entry = g_census_walk.result.paths.back();
  OwnedString arg(path);
  const GDExtensionConstTypePtr args[1] = {arg.data};
  std::uint8_t cached = 0;
  ptrcall(kLoaderHasCached, loader, args, &cached);
  if (cached == 0) {
    return;
  }
  RefSlot res;
  cached_ref(loader, args, &res.slot);
  void *object = res.object();
  if (object == nullptr) {
    return;
  }
  if (path.compare(0, std::strlen("res://.godot/imported/"), "res://.godot/imported/") == 0) ++g_census_walk.imported_hits;
  entry.kind = CensusKind::Other;
  if (g_iface.object_cast_to(object, font_tag) != nullptr) {
    entry.kind = CensusKind::Font;
    for (std::uint64_t rid : rids_of_font(object)) {
      census_font(rid);
    }
  } else if (g_iface.object_cast_to(object, ctex_tag) != nullptr) {
    entry.kind = CensusKind::Compressed;
    g_census_walk.result.compressed[get_rid(kResourceGetRid, object)] = path;
  } else if (canvas_tag != nullptr && g_iface.object_cast_to(object, canvas_tag) != nullptr) {
    // PM9: a cached CanvasTexture, by its RID and path (re-fetched at adoption).
    entry.kind = CensusKind::Canvas;
    g_census_walk.result.canvas_textures[get_rid(kResourceGetRid, object)] = path;
  }
}

std::vector<std::string> census_strings(void *packed) {
  const unsigned char *cow = nullptr;
  std::memcpy(&cow, static_cast<unsigned char *>(packed) + 8, sizeof(cow));
  std::vector<std::string> out;
  for (std::int64_t i = 0; i < cowdata_size(cow); ++i) out.push_back(utf8_of(cow + i * 8));
  return out;
}

void census_listing_prepare(void *loader) {
  auto &walk = g_census_walk;
  walk.listing_ready = true;
  walk.resumable = true;
  for (int i = kLoaderExtensions; i <= kDirNavigational; ++i)
    if (!g_bind[i]) walk.resumable = false;
  g_res_stats.census_listing_mode = walk.resumable ? "resumable" : "list_directory";
  if (!walk.resumable) return;
  // An empty type includes loaders whose handles_type accepts only a concrete Resource
  // subclass (for example CompressedTexture2D). This is list_directory's untyped set.
  OwnedString type("");
  const GDExtensionConstTypePtr args[] = {type.data};
  Builtin extensions(GDEXTENSION_VARIANT_TYPE_PACKED_STRING_ARRAY);
  ptrcall(kLoaderExtensions, loader, args, extensions.ptr());
  for (auto extension : census_strings(extensions.ptr())) {
    if (!extension.empty() && extension.front() == '.') extension.erase(0, 1);
    for (auto &c : extension) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    walk.extensions.insert(std::move(extension));
  }
}

std::uint32_t census_directory(void *loader) {
  auto &walk = g_census_walk;
  auto &stack = walk.stack;
  auto &dir = stack.back();
  if (!dir.listed) {
    if (!walk.listing_ready) census_listing_prepare(loader);
    if (!walk.resumable) {
      Builtin list(GDEXTENSION_VARIANT_TYPE_PACKED_STRING_ARRAY);
      OwnedString arg(dir.path);
      const GDExtensionConstTypePtr args[] = {arg.data};
      ptrcall(kLoaderListDirectory, loader, args, list.ptr());
      dir.names = census_strings(list.ptr());
      dir.listed = true;
      return static_cast<std::uint32_t>(dir.names.size());
    }
    if (!dir.listing) {
      dir.listing = std::make_unique<CensusListing>();
      OwnedString path(dir.path);
      const GDExtensionConstTypePtr args[] = {path.data};
      ptrcall(kDirOpen, nullptr, args, &dir.listing->ref.slot);
      if (!dir.listing->ref.object()) {
        dir.listing.reset();
        dir.listed = true;
        return 0;
      }
      // ResourceLoader uses raw get_next, including hidden entries. The public bind
      // filters them, so enable both flags and skip navigation explicitly below.
      const std::uint8_t yes = 1;
      const GDExtensionConstTypePtr flags[] = {&yes};
      ptrcall(kDirHidden, dir.listing->ref.object(), flags, nullptr);
      ptrcall(kDirNavigational, dir.listing->ref.object(), flags, nullptr);
      std::int64_t error = 0;
      ptrcall(kDirBegin, dir.listing->ref.object(), nullptr, &error);
      if (error != 0) {
        dir.listing.reset();
        dir.listed = true;
        return 0;
      }
      dir.listing->begun = true;
    }
    std::uint32_t entries = 0;
    for (; entries < kCensusListingBatch; ++entries) {
      Builtin value(GDEXTENSION_VARIANT_TYPE_STRING);
      ptrcall(kDirNext, dir.listing->ref.object(), nullptr, value.ptr());
      auto name = utf8_of(value.ptr());
      if (name.empty()) {
        dir.listing.reset();
        std::sort(dir.names.begin(), dir.names.end());
        dir.names.erase(std::unique(dir.names.begin(), dir.names.end()), dir.names.end());
        dir.listed = true;
        break;
      }
      if (get_bool(kDirIsDir, dir.listing->ref.object())) {
        if (name != "." && name != "..") dir.names.push_back(name + "/");
        continue;
      }
      const auto ends = [&](const char *suffix) {
        const auto n = std::strlen(suffix);
        return name.size() >= n && name.compare(name.size() - n, n, suffix) == 0;
      };
      // The importer recognizes any existing .import sidecar, even for an unknown
      // extension. Seeing that sidecar supplies its resource name without an exists call.
      const bool imported = ends(".import");
      if (imported || ends(".remap") || ends(".uid")) name.resize(name.rfind('.'));
      if (ends(".gdc")) name.replace(name.size() - 4, 4, ".gd");
      auto lower = name;
      for (auto &c : lower) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
      // This iterator assumes each loader's _recognize_path stays within its advertised
      // extensions. Narrowing (for example a subset of .tres) is covered; widening
      // beyond those extensions would lose census paths.
      bool recognized = imported;
      for (auto dot = lower.find('.'); !recognized && dot != std::string::npos;
           dot = lower.find('.', dot + 1))
        recognized = walk.extensions.count(lower.substr(dot + 1)) != 0;
      if (recognized) dir.names.push_back(std::move(name));
    }
    return entries;
  }
  if (dir.cursor == dir.names.size()) {
    stack.pop_back();
    return 0;
  }
  const auto &name = dir.names[dir.cursor++];
  const auto path = dir.path.back() == '/' ? dir.path + name : dir.path + "/" + name;
  if (!name.empty() && name.back() == '/') {
    if (dir.depth < 32) stack.push_back({path, dir.depth + 1, false, {}, 0, {}});
  } else if (walk.result.paths.size() < 200000) {
    census_path(loader, path);
  } else {
    stack.clear();
  }
  return 0;
}

void add_theme_fonts(std::vector<std::uint64_t> *fonts) {
  void *db = singleton_object("ThemeDB");
  if (db == nullptr) {
    return;
  }
  {
    RefSlot font;
    ptrcall(kThemeDbGetFallbackFont, db, nullptr, &font.slot);
    if (font.object() != nullptr) {
      for (std::uint64_t rid : rids_of_font(font.object())) fonts->push_back(rid);
    }
  }
  for (BindId theme_bind : {kThemeDbGetDefaultTheme, kThemeDbGetProjectTheme}) {
    RefSlot theme;
    ptrcall(theme_bind, db, nullptr, &theme.slot);
    if (theme.object() == nullptr) {
      continue;
    }
    RefSlot font;
    ptrcall(kThemeGetDefaultFont, theme.object(), nullptr, &font.slot);
    if (font.object() != nullptr) {
      for (std::uint64_t rid : rids_of_font(font.object())) fonts->push_back(rid);
    }
  }
}
}  // namespace

namespace rs_adopt_impl {
// Caller holds g_res_mutex for this slice only. Even an expired deadline performs one
// unit, so arbitrarily small budgets make progress. Listings yield between entry batches.
bool census_step_locked(std::uint64_t deadline, std::uint64_t (*clock)()) {
  if (!g_bind[kLoaderListDirectory] || !g_bind[kLoaderGetCachedRef]) {
    g_res_stats.census_listing_mode = "census-unavailable";
    return false;
  }
  if (g_census.built) return true;
  const auto t0 = clock();
  auto &walk = g_census_walk;
  ++walk.slices;
  RefSlot ts_holder;
  void *ts = nullptr;
  bool ts_resolved = false;
  do {
    const auto unit_t0 = clock();
    const char *unit_kind = nullptr;
    std::string unit_path;
    std::uint32_t unit_entries = 0;
    if (walk.phase == CensusWalk::Themes) {
      unit_kind = "theme";
      void *db = singleton_object("ThemeDB");
      RefSlot font, theme;
      if (db) {
        if (walk.theme == 0) ptrcall(kThemeDbGetFallbackFont, db, nullptr, &font.slot);
        else {
          ptrcall(walk.theme == 1 ? kThemeDbGetDefaultTheme : kThemeDbGetProjectTheme,
                  db, nullptr, &theme.slot);
          if (theme.object()) ptrcall(kThemeGetDefaultFont, theme.object(), nullptr, &font.slot);
        }
        if (font.object()) for (auto rid : rids_of_font(font.object())) census_font(rid);
      }
      if (++walk.theme == 3) {
        walk.loader = singleton_object("ResourceLoader");
        walk.font_tag = Tags::tag("Font");
        walk.ctex_tag = Tags::tag("CompressedTexture2D");
        walk.canvas_tag = Tags::tag("CanvasTexture");
        walk.stack.push_back({"res://", 0, false, {}, 0, {}});
        walk.phase = CensusWalk::Directories;
      }
    } else if (walk.phase == CensusWalk::Directories) {
      if (walk.loader && walk.font_tag && walk.ctex_tag && !walk.stack.empty()) {
        const auto &dir = walk.stack.back();
        if (!dir.listed) {
          unit_kind = "listing";
          unit_path = dir.path;
        } else if (dir.cursor < dir.names.size()) {
          unit_kind = "entry";
          unit_path = dir.path.back() == '/' ? dir.path + dir.names[dir.cursor]
                                           : dir.path + "/" + dir.names[dir.cursor];
        }
        const auto entries = census_directory(walk.loader);
        if (unit_kind && std::strcmp(unit_kind, "listing") == 0) unit_entries = entries;
      } else walk.phase = CensusWalk::Glyphs;
    } else if (walk.phase == CensusWalk::Glyphs) {
      unit_kind = "glyphs";
      if (!ts_resolved) {
        ts = text_server(&ts_holder);
        ts_resolved = true;
      }
      if (!ts || walk.font == walk.fonts.size()) walk.phase = CensusWalk::Done;
      else {
        const auto font = walk.fonts[walk.font];
        if (!walk.sizes) {
          walk.sizes = std::make_unique<Builtin>(GDEXTENSION_VARIANT_TYPE_ARRAY);
          const GDExtensionConstTypePtr args[] = {&font};
          ptrcall(kTsFontGetSizeCacheList, ts, args, walk.sizes->ptr());
        } else if (walk.page < walk.pages) {
          walk.result.pages.push_back({font, {walk.key[0], walk.key[1]}, walk.page++});
        } else if (walk.size < array_size(walk.sizes->ptr())) {
          walk.page = walk.pages = 0;
          if (array_element(walk.sizes->ptr(), walk.size++, GDEXTENSION_VARIANT_TYPE_VECTOR2I,
                            &walk.key)) {
            const GDExtensionConstTypePtr args[] = {&font, walk.key};
            ptrcall(kTsFontGetTextureCount, ts, args, &walk.pages);
          }
        } else {
          walk.sizes.reset();
          walk.size = walk.page = walk.pages = 0;
          ++walk.font;
        }
      }
    } else {
      g_census = std::move(walk.result);
      g_census.built = true;
      g_census.built_this_arm = true;
      g_census.fonts_validated = true;
      g_res_stats.fonts = static_cast<std::uint32_t>(walk.fonts.size());
      g_res_stats.cached_compressed = static_cast<std::uint32_t>(g_census.compressed.size());
      g_res_stats.cache_paths = static_cast<std::uint32_t>(g_census.paths.size());
    }
    const auto unit_ns = clock() - unit_t0;
    if (unit_kind && unit_ns > walk.unit_max_ns) {
      walk.unit_max_ns = unit_ns;
      walk.unit_max_kind = unit_kind;
      walk.unit_max_path = std::move(unit_path);
      walk.unit_max_entries = unit_entries;
    }
  } while (!g_census.built && clock() < deadline);
  const auto slice_ns = clock() - t0;
  walk.elapsed_ns += slice_ns;
  walk.slice_max_ns = std::max(walk.slice_max_ns, slice_ns);
  g_res_stats.census_ns = walk.elapsed_ns;
  g_res_stats.census_slices = walk.slices;
  g_res_stats.census_imported_hits = walk.imported_hits;
  g_res_stats.census_slice_max_ns = walk.slice_max_ns;
  g_res_stats.census_unit_max_ns = walk.unit_max_ns;
  g_res_stats.census_unit_max_kind = walk.unit_max_kind;
  g_res_stats.census_unit_max_path = walk.unit_max_path;
  g_res_stats.census_unit_max_entries = walk.unit_max_entries;
  g_res_stats.census_listing_mode = walk.listing_ready ? (walk.resumable ? "resumable" : "list_directory") : "";
  if (g_census.built) g_census_wanted.store(false, std::memory_order_relaxed);
  return g_census.built;
}

// A resource loaded since the census has a server path even though no texture-create hook
// ran in lean mode. Validate the cached resource at that path by class and RID at reference time.
bool census_compressed_at_reference(std::uint64_t rid) {
  void *loader = singleton_object("ResourceLoader");
  void *server = singleton_object("RenderingServer");
  if (!loader || !server) return false;
  std::string path;
  const auto found = g_census.compressed.find(rid);
  if (found != g_census.compressed.end()) path = found->second;
  else {
    Builtin text(GDEXTENSION_VARIANT_TYPE_STRING);
    const GDExtensionConstTypePtr args[] = {&rid};
    ptrcall(kRsTextureGetPath, server, args, text.ptr());
    path = utf8_of(text.ptr());
  }
  if (path.empty()) return false;
  OwnedString arg(path);
  const GDExtensionConstTypePtr args[] = {arg.data};
  std::uint8_t cached = 0;
  ptrcall(kLoaderHasCached, loader, args, &cached);
  if (!cached) return false;
  RefSlot resource;
  cached_ref(loader, args, &resource.slot);
  void *object = resource.object();
  void *tag = Tags::tag("CompressedTexture2D");
  if (!object || !tag || !as(object, tag) || get_rid(kResourceGetRid, object) != rid) return false;
  g_census.compressed[rid] = path;
  return true;
}

// Font caches can grow or disappear between arms. Resolve only when an atlas lookup needs them,
// and retain no resource reference across arms; refresh TextServer pages before their first lookup.
void revalidate_census_fonts() {
  if (g_census.fonts_validated) return;
  std::vector<std::uint64_t> fonts;
  add_theme_fonts(&fonts);
  void *loader = singleton_object("ResourceLoader");
  void *font_tag = Tags::tag("Font");
  if (loader && font_tag) {
    for (auto &entry : g_census.paths) {
      if (entry.kind != CensusKind::Font && entry.kind != CensusKind::Unknown) continue;
      OwnedString path(entry.path);
      const GDExtensionConstTypePtr args[] = {path.data};
      std::uint8_t cached = 0;
      ptrcall(kLoaderHasCached, loader, args, &cached);
      if (!cached) continue;
      RefSlot resource;
      cached_ref(loader, args, &resource.slot);
      void *object = resource.object();
      if (!object) continue;
      if (!as(object, font_tag)) continue;
      entry.kind = CensusKind::Font;
      const auto rids = rids_of_font(object);
      fonts.insert(fonts.end(), rids.begin(), rids.end());
    }
  }
  std::sort(fonts.begin(), fonts.end());
  fonts.erase(std::unique(fonts.begin(), fonts.end()), fonts.end());
  g_census.pages.clear();
  RefSlot ts_holder;
  void *ts = text_server(&ts_holder);
  if (ts) for (const auto font : fonts) {
    Builtin sizes(GDEXTENSION_VARIANT_TYPE_ARRAY);
    const GDExtensionConstTypePtr a1[] = {&font};
    ptrcall(kTsFontGetSizeCacheList, ts, a1, sizes.ptr());
    for (std::int64_t i = 0; i < array_size(sizes.ptr()); ++i) {
      std::int32_t size[2] = {};
      if (!array_element(sizes.ptr(), i, GDEXTENSION_VARIANT_TYPE_VECTOR2I, &size)) continue;
      const GDExtensionConstTypePtr a2[] = {&font, size};
      std::int64_t count = 0;
      ptrcall(kTsFontGetTextureCount, ts, a2, &count);
      for (std::int64_t page = 0; page < count; ++page)
        g_census.pages.push_back({font, {size[0], size[1]}, page});
    }
  }
  g_census.fonts_validated = true;
}
}  // namespace rs_adopt_impl

void adopt_census_attach(bool dummy_host) {
  if (dummy_host) return;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (engine_profile().legacy_scene_api) {
    g_res_stats.census_listing_mode = "census-unavailable";
    return;
  }
  if (!g_census.built) g_census_wanted.store(true, std::memory_order_relaxed);
}

void adopt_census_detach() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_census_wanted.store(false, std::memory_order_relaxed);
  if (!g_census.built) {
    g_census_walk = CensusWalk();
    g_res_stats.census_ns = g_res_stats.census_slices = 0;
    g_res_stats.census_slice_max_ns = g_res_stats.census_unit_max_ns = 0;
    g_res_stats.census_unit_max_kind.clear();
    g_res_stats.census_unit_max_path.clear();
    g_res_stats.census_unit_max_entries = 0;
    g_res_stats.census_listing_mode.clear();
    g_res_stats.census_imported_hits = 0;
  }
}

void adopt_census_frame(std::uint64_t budget_us, std::uint64_t (*clock)()) {
  if (!g_census_wanted.load(std::memory_order_relaxed)) return;
  const auto tick = clock ? clock : now_ns;
  adopt_census_step(tick() + budget_us * 1000, tick);
}

bool adopt_census_step(std::uint64_t deadline, std::uint64_t (*clock)()) {
  if (!adopt_binds_ready(nullptr)) return false;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return census_step_locked(deadline, clock ? clock : now_ns);
}
#ifdef GRC_ADOPT_TEST
std::vector<std::string> adopt_census_test_snapshot() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  const auto &result = g_census.built ? g_census : g_census_walk.result;
  std::vector<std::string> out;
  out.push_back(g_census.built ? "built" : "partial");
  for (const auto &p : result.paths) out.push_back(p.path + ":" + std::to_string(static_cast<int>(p.kind)));
  for (auto font : g_census_walk.fonts) out.push_back("font:" + std::to_string(font));
  for (const auto &p : result.pages) out.push_back("page:" + std::to_string(p.font) + ":" +
      std::to_string(p.size[0]) + ":" + std::to_string(p.size[1]) + ":" + std::to_string(p.page));
  for (const auto &p : result.compressed) out.push_back("compressed:" + std::to_string(p.first) + ":" + p.second);
  for (const auto &p : result.canvas_textures) out.push_back("canvas:" + std::to_string(p.first) + ":" + p.second);
  return out;
}
#endif

}  // namespace rs
}  // namespace grc
