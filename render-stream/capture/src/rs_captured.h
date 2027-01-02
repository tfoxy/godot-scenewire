// A captured frame holds its wire state and the resource bodies needed to publish it.
// Bodies are shared across snapshots, so publication bases and stale snapshots keep their
// versions alive. Inline dynamic mesh backing stays in the raw map only while something reads its
// hashes; otherwise its bytes are only summed for the budget. The serving view limits which bodies
// are pinned for HTTP.
//
//// Engine-free, header-only.
#ifndef GRC_RS_CAPTURED_H
#define GRC_RS_CAPTURED_H

#include "rs_page_allocator.h"
#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "rs2_snapshot.h"
#include "rs_basis_demand.h"
#include "rs_tweens.h"
#include "rs_shared_map.h"

namespace grc {
namespace rs {

// the coding a payload body is held in. A GRT1 texture body
// is coded once where it is built (the texture worker, or the hook under GRC_TEXTURE_WORKERS=sync)
// with the host's HTTP coding (GRC_HTTP_ENCODING, zstd by default) when that makes it smaller, and
// the mirror, the served set and every snapshot then share only that coded body. The content hash
// and every wire size stay the identity payload's (rs_payload_rest.h).
enum class RestCoding : std::uint8_t { Identity, Zstd, Gzip };  // live::Coding's values
struct RestSibling;  // rs_payload_rest.h
struct DecodedFrom;  // rs_texture_source.h
class PayloadRecipe;  // rs_payload_recipe.h

// One payload body: the bytes as held (identity, or coded), plus the facts of the coding.
// Everything that only moves the pointer or weighs it sees a vector; anything that reads the
// identity content goes through rs::identity_of() (rs_payload_rest.h).
class PayloadBytes : public PageBytes {
 public:
  using PageBytes::PageBytes;
  PayloadBytes() = default;
  explicit PayloadBytes(PageBytes &&bytes) : PageBytes(std::move(bytes)) {}
  explicit PayloadBytes(std::vector<std::uint8_t> &&bytes)
      : PageBytes(bytes) {}

  RestCoding rest = RestCoding::Identity;
  // Coded, or a recipe: the identity payload's size. Identity: unused (size() is it).
  std::uint64_t identity_bytes = 0;
  // Set once the at-rest coding was tried on this body (an identity body with it set did not
  // shrink, or is not a GRT1 payload); the served-at-rest census counts an untried texture body.
  mutable bool rest_tried = false;
  // The at-rest-keep-identity sabotage (GRC_AT_REST_FAULT=keep-identity) only: the identity body
  // kept beside the coded one, the defect the TDR review found (Review record item 10).
  std::shared_ptr<const PageBytes> kept_identity;
  // The same payload in the host's second HTTP coding (GRC_HTTP_ENCODING's second entry), made
  // on the sibling pool when a request needs it (rs_payload_rest.h "Sibling coding").
  // Read and written only under that module's mutex; never part of held_bytes(), which a map
  // caches at insert (the census counts it apart).
  mutable std::shared_ptr<RestSibling> sibling;
  // A decoded texture payload: the block body it was decoded from, and its page previews (a few
  // kilobytes, outside held_bytes(); the census counts them). Set before the body is shared.
  std::shared_ptr<const DecodedFrom> decoded_from;
  // A body with no bytes of its own: how to make the payload when someone needs it
  // (rs_payload_recipe.h). Readers of the content go through settled() or identity_of().
  std::shared_ptr<PayloadRecipe> recipe;

  bool coded() const { return rest != RestCoding::Identity; }
  // The identity payload's size: the hash's bytes, every wire `payload_bytes`.
  std::uint64_t identity_size() const { return coded() || recipe != nullptr ? identity_bytes : size(); }
  // The bytes this body holds in memory (the budget's and retained_bytes' unit). A recipe holds none:
  // its block body is a payload of its own in every map that holds the recipe, and once made its
  // finished body is counted by ServedResources::materialized_bytes().
  std::uint64_t held_bytes() const {
    return size() + (kept_identity != nullptr ? kept_identity->size() : 0);
  }
};
using PayloadPtr = std::shared_ptr<const PayloadBytes>;
// Content hash (64 lowercase hex) -> the complete payload: render-stream-texture/1,
// render-stream-mesh/1, render-stream-shader/1 or a rigid3d world's render-stream-mesh3d/1 or /2.
// a persistent, copy-on-write map
// (rs_shared_map.h), so a snapshot whose payloads did not move shares the previous one's map, and
// the serving and budget code walks two maps over their differing chunks only. Its weight() is
// payload_map_bytes().
template <>
struct SharedMapWeight<PayloadPtr> {
  static std::uint64_t of(const PayloadPtr &payload) {
    return payload != nullptr ? payload->held_bytes() : 0;  // TDR: the bytes held, coded or not
  }
};
using PayloadMap = SharedStrMap<PayloadPtr>;
using PayloadKeys = SharedStrMap<bool>;

// How many entries name a payload hash, by the rule of rs2_diff.h payload_names() -- `main` as
// an `ok` image's hash or opacity proof, a static `ok` mesh's surface or an `ok` payload-source
// shader's code, `variant` as an image variant body -- and its payload_bytes. A hash no entry names has
// no entry. records_before() asks it whether a hash is named by an entry two states share.
struct NameCount {
  std::uint32_t main = 0;
  std::uint32_t astc_proof = 0;  // Subset of main stripped from a view without ASTC.
  std::uint32_t variant = 0;
  std::uint64_t payload_bytes = 0;
};
using NameIndex = SharedStrMap<NameCount>;

// The names one table entry adds to payload_names() (rs2_diff.cpp collect_names: the same rule,
// entry by entry): add(hash, payload_bytes, kind) for each, empty hashes skipped.
enum class NameKind : std::uint8_t { Main, AstcProof, Variant };

template <typename Add>
void texture_entry_names(const rs2::TextureEntry &t, Add add) {
  if (t.kind != rs2::TextureKind::Image || t.status != rs2::TextureStatus::Ok) {
    return;
  }
  if (t.has_hash && !t.hash.empty()) {
    add(t.hash, t.payload_bytes, NameKind::Main);
  }
  for (const rs2::TextureVariant &v : t.variants) {
    if (!v.hash.empty()) {
      add(v.hash, v.payload_bytes, NameKind::Variant);
    }
    if (!v.opacity_hash.empty()) {
      add(v.opacity_hash, v.opacity_payload_bytes,
          rs2::is_astc(v.encoding) ? NameKind::AstcProof : NameKind::Main);
    }
  }
}
template <typename Add>
void mesh_entry_names(const rs2::MeshEntry &m, Add add) {
  // A dynamic mesh (W11b: `ok`, flagged, with a surface) names nothing.
  if (m.status != rs2::MeshStatus::Ok || (m.dynamic && !m.surfaces.empty())) {
    return;
  }
  for (const rs2::MeshSurface &surface : m.surfaces) {
    if (!surface.hash.empty()) {
      add(surface.hash, surface.payload_bytes, NameKind::Main);
    }
  }
}
template <typename Add>
void shader_entry_names(const rs2::ShaderEntry &sh, Add add) {
  if (sh.status == rs2::ShaderStatus::Ok && sh.has_source &&
      sh.source == rs2::ShaderSource::Payload && sh.has_hash && !sh.hash.empty()) {
    add(sh.hash, sh.payload_bytes, NameKind::Main);
  }
}

class TextureJob;  // rs_texture_worker.h

// one `ok` image entry of `state.textures` whose hash and
// payload a texture worker has not delivered yet. Its entry carries an empty hash until
// resolve_captured() (rs_texture_worker.h) fills it.
struct PendingTexture {
  std::size_t index = 0;  // into state.textures
  std::shared_ptr<TextureJob> job;
  // The ASTC variants the image can get: resolve_captured() marks its entry pending for those the
  // snapshot's demand wants of the worker's copy.
  PerKind<bool> astc_eligible{};
};

// A publish-pending texture may be retained by a one-shot viewport even after
// its mirror record is freed. Its eventual ok entry and worker belong to that drawing.
struct OncePendingTexture {
  rs2::TextureEntry ready;
  PendingTexture pending;
};

namespace flipbooks { struct Frame; }
namespace rigid3d { class WorldBlock; }

struct OnceIncomplete {
  std::set<std::uint32_t> items, textures, materials, shaders, canvases;
};

struct OncePendingMap {
  std::uint32_t texture = 0;
  std::uint32_t normal = 0;
  std::uint32_t specular = 0;
  bool operator==(const OncePendingMap &) const = default;
};

// Bodies introduced by a projected picture, and its additional keyed bytes.
// Once those pictures are released, older bases can finish sending their
// resources without holding the next publication over the budget.
struct OnceBudgetExtra {
  std::uint64_t generation = 0;
  PayloadKeys hashes;
  std::uint64_t keyed_bytes = 0;
};

struct Captured {
  std::shared_ptr<const rigid3d::WorldBlock> rigid3d;
  std::shared_ptr<const tweens::Frame> tweens;  // Main-thread poses and Godot frame time.
  std::optional<std::uint64_t> flipbook_time_us;
  std::uint64_t flipbook_grant_epoch = 0;
  std::shared_ptr<const flipbooks::Frame> flipbooks;
  // A separate view for granted live connections. It holds extra texture entries and bodies.
  std::shared_ptr<const Captured> flipbook_view;
  std::shared_ptr<const rs2::Snapshot> flipbook_unprojected_state;
  rs2::Snapshot state;
  // The demand whose pending names `state` carries. A viewer wanting more must not be sent it.
  // It covers every demand where nothing is published as pending.
  BasisDemand generated_demand = BasisDemand::all();
  // Ready resource bodies, including the backing for inline dynamic mesh surfaces that carry a
  // content hash. A surface with a capture-local key (rs2::MeshSurface::hash_is_key) is in none of
  // the maps below: nothing looks it up by name, its body travels in MeshSurface::body, and
  // `keyed_bytes` weighs it. So a new pose of such a mesh changes none of them.
  PayloadMap payloads;
  // A copy inherits the exclusion set, even when projection or worker completion invalidates
  // its name index and adds bodies. The mirror shares the filtered map for its original state.
  PayloadKeys dynamic_only;
  PayloadMap serving_source;
  PayloadMap serving_map;

  PayloadMap serving_payloads() const {
    if (dynamic_only.empty()) {
      return payloads;
    }
    PayloadMap result = serving_map;
    const auto remove = [&](const PayloadMap::value_type &entry) {
      result.erase(entry.first);
    };
    const auto add = [&](const PayloadMap::value_type &entry) {
      if (dynamic_only.count(entry.first) == 0) {
        result.set(entry.first, entry.second);
      }
    };
    diff_shared_maps(serving_source, payloads, remove, add,
        [&](const PayloadMap::value_type &before, const PayloadMap::value_type &after) {
          if (before.second != after.second) {
            add(after);
          }
        });
    return result;
  }
  // Empty unless GRC_TEXTURE_WORKERS=<N> left a texture's content to a worker (G8kw).
  std::vector<PendingTexture> pending;
  std::vector<OncePendingTexture> once_pending;
  std::vector<OncePendingMap> once_pending_maps;
  std::vector<rs2::PointLightEntry> once_pending_lights;
  std::shared_ptr<const OnceIncomplete> once_incomplete;
  // Retained only until the resource-budget verdict, including through HoldBack.
  std::shared_ptr<const Captured> once_unprojected;
  // Stamp the copy before HoldBack can delay its publication past a release.
  std::uint64_t once_budget_generation = 0;
  std::shared_ptr<const OnceBudgetExtra> once_budget_extra;
  // Clock for a retained TIME shader; only projection may put it on the wire.
  std::optional<double> once_shader_time;
  // some dynamic mesh surface of `state` carries a capture-local key, not
  // its SHA-256 (rs2::MeshSurface::hash_is_key): only a /11-or-later connection may be sent it.
  bool keyed_surfaces = false;
  // The payload_bytes of those surfaces, summed: the memory `payloads` does not account for
  // (keyed_snapshot_bytes()).
  std::uint64_t keyed_bytes = 0;
  // HC4b: the mirror's name index of `state` (NameIndex), valid only while `names_valid` (a
  // snapshot the mirror built). PassthroughView shares the index, excluding ASTC proofs when
  // counting main names. Other table rewrites invalidate it and force a full walk.
  NameIndex names;
  bool names_valid = false;
  bool names_without_astc = false;
  std::uint64_t names_inline_max = 0;
  std::uint64_t inline_count = 0;
  std::uint64_t inline_count_without_astc = 0;
  std::uint64_t inline_count_variants = 0;
};

// One payload a snapshot names (G5e): an `ok` image entry, or one surface of an `ok` mesh entry.
struct PayloadRef {
  const std::string *hash = nullptr;
  std::uint64_t payload_bytes = 0;
  const rs2::TextureEntry *texture = nullptr;  // set for a texture payload (GRT1)
  const rs2::MeshSurface *surface = nullptr;   // set for a mesh surface payload (GRM1)
  const rs2::ShaderEntry *shader = nullptr;    // set for a shader code payload (GRP1, G55d)
};

// Every payload `state` names, in table order: the `ok` image textures by id, then each `ok`
// mesh's surfaces by mesh id and surface index, then (G55d) each `ok` shader
// whose code travels as a payload (`source: "payload"`; never a `withheld` one, D4) by shader id
// (render-stream.md "Resource record": inline records go out in table order). A hash may
// repeat.
//
// W11b (render-stream.md "Meshes"): with `skip_dynamic` (a /11 stream) the surfaces of a
// dynamic `ok` mesh are left out -- they travel in the transaction's `mesh_u8`, so they take no
// resource record, store file or HTTP route. Every older stream names them as payloads, as the
// snapshot still holds their GRM1 payload and hash while something reads dynamic hashes. Of a
// snapshot with keyed surfaces (Captured::keyed_surfaces) only the `skip_dynamic` refs have a
// payload in its map.
inline std::vector<PayloadRef> payload_refs(const rs2::Snapshot &state, bool skip_dynamic = false) {
  std::vector<PayloadRef> out;
  for (const rs2::TextureEntry &entry : state.textures) {
    if (entry.kind == rs2::TextureKind::Image && entry.status == rs2::TextureStatus::Ok &&
        entry.has_hash) {
      PayloadRef ref;
      ref.hash = &entry.hash;
      ref.payload_bytes = entry.payload_bytes;
      ref.texture = &entry;
      out.push_back(ref);
    }
  }
  for (const rs2::MeshEntry &mesh : state.meshes) {
    if (mesh.status != rs2::MeshStatus::Ok ||
        (skip_dynamic && mesh.dynamic && !mesh.surfaces.empty())) {
      continue;
    }
    for (const rs2::MeshSurface &surface : mesh.surfaces) {
      PayloadRef ref;
      ref.hash = &surface.hash;
      ref.payload_bytes = surface.payload_bytes;
      ref.surface = &surface;
      out.push_back(ref);
    }
  }
  for (const rs2::ShaderEntry &shader : state.shaders) {
    if (shader.status != rs2::ShaderStatus::Ok || !shader.has_source ||
        shader.source != rs2::ShaderSource::Payload || !shader.has_hash) {
      continue;
    }
    PayloadRef ref;
    ref.hash = &shader.hash;
    ref.payload_bytes = shader.payload_bytes;
    ref.shader = &shader;
    out.push_back(ref);
  }
  return out;
}

// The payload bytes a map holds, each distinct hash once (HC4b: kept by the map).
inline std::uint64_t payload_map_bytes(const PayloadMap &map) { return map.weight(); }

// P3-CAP: payload_map_bytes() of the union of `maps` (each distinct hash once, the first map
// holding it supplies its bytes), without building the union. HC4b: the first map's bytes are
// kept by the map, and each later one adds only the hashes it holds beyond the first (its
// differences from it) that no earlier map holds.
inline std::uint64_t payload_union_bytes(const std::vector<const PayloadMap *> &maps) {
  std::uint64_t total = 0;
  const PayloadMap *first = nullptr;
  for (std::size_t i = 0; i < maps.size(); ++i) {
    if (maps[i] == nullptr) {
      continue;
    }
    if (first == nullptr) {
      first = maps[i];
      total += first->weight();
      continue;
    }
    bool repeat = false;
    for (std::size_t j = 0; j < i && !repeat; ++j) {
      repeat = maps[j] != nullptr && maps[j]->same(*maps[i]);
    }
    if (repeat) {
      continue;
    }
    diff_shared_maps(
        *first, *maps[i], [](const PayloadMap::value_type &) {},
        [&](const PayloadMap::value_type &entry) {
          bool earlier = false;
          for (std::size_t j = 0; j < i && !earlier; ++j) {
            earlier = maps[j] != nullptr && maps[j] != first && maps[j]->count(entry.first) != 0;
          }
          if (!earlier && entry.second != nullptr) {
            total += entry.second->held_bytes();
          }
        },
        [](const PayloadMap::value_type &, const PayloadMap::value_type &) {});
  }
  return total;
}

// The keyed surfaces' bytes of the snapshots still held, each distinct snapshot once (null ones
// are skipped). Two snapshots may share a body, which then counts once per snapshot: the retained
// budget may overestimate these bytes and never under-counts them. Telling shared bodies apart
// would take a walk over every surface of every snapshot at each frame.
inline std::uint64_t keyed_snapshot_bytes(const std::vector<const Captured *> &held) {
  std::uint64_t total = 0;
  for (std::size_t i = 0; i < held.size(); ++i) {
    const auto end = held.begin() + static_cast<std::ptrdiff_t>(i);
    if (held[i] != nullptr && std::find(held.begin(), end, held[i]) == end) {
      total += held[i]->keyed_bytes;
    }
  }
  return total;
}

// payload_union_bytes() by the full walk (P3-CAP's), for the HC4b shadow oracle.
inline std::uint64_t payload_union_bytes_full(const std::vector<const PayloadMap *> &maps) {
  std::uint64_t total = 0;
  for (std::size_t i = 0; i < maps.size(); ++i) {
    if (maps[i] == nullptr) {
      continue;
    }
    for (const auto &entry : *maps[i]) {
      bool earlier = false;
      for (std::size_t j = 0; j < i && !earlier; ++j) {
        earlier = maps[j] != nullptr && maps[j]->count(entry.first) != 0;
      }
      if (!earlier && entry.second != nullptr) {
        total += entry.second->held_bytes();
      }
    }
  }
  return total;
}

}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_CAPTURED_H
