#pragma once

#include "rs_mirror.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

#pragma GCC visibility push(hidden)

namespace grc {
namespace rs {

using namespace rs2;  // NOLINT: the wire types are the mirror's own types

namespace rs_mirror_impl {

extern constinit std::atomic<bool> g_default_hc_shadow;
extern constinit std::atomic<std::uint64_t> g_hc_shadow_mismatches;

inline std::string u64(std::uint64_t value) { return std::to_string(value); }

inline void log_line(const std::string &text) {
  std::fprintf(stdout, "[grc] stream: %s\n", text.c_str());
  std::fflush(stdout);
}

// A command that names a texture-table entry through `tex` (render-stream.md "Draw commands";
// render-stream.md "Draw commands" adds the msdf region; render-stream.md "Draw commands" the /4 ops
// that carry `tex`, add_mesh included since G5e).
inline bool names_texture(const Command &command) {
  switch (command.kind) {
    case CommandKind::AddTextureRect:
    case CommandKind::AddTextureRectRegion:
    case CommandKind::AddMsdfTextureRectRegion:
    case CommandKind::AddPrimitive:
    case CommandKind::AddPolygon:
    case CommandKind::AddTriangleArray:
    case CommandKind::AddNinePatch:
    case CommandKind::AddMesh:
    case CommandKind::AddMultimesh:  // PM1 rule 7: `tex` as every /4 op with one
    case CommandKind::AddParticles:  // PM5: `tex` as every /4 op with one
      return true;
    default:
      return false;
  }
}

// The variant bodies the mirror holds for `entry`'s variants (block and generated).
inline void variant_bodies_of(const rs2::TextureEntry &entry, const PayloadCopy &copy,
                       const auto &generated, auto &&add) {
  for (const rs2::TextureVariant &variant : entry.variants) {
    if (!copy.block_hash.empty() && variant.hash == copy.block_hash &&
        copy.block_bytes != nullptr) {
      add(variant.hash, copy.block_bytes);
      if (!variant.opacity_hash.empty() && copy.opacity_bytes != nullptr)
        add(variant.opacity_hash, copy.opacity_bytes);
      continue;
    }
    for (const auto &made : generated) {
      if (made.made.hash.empty() || variant.hash != made.made.hash || made.bytes == nullptr) continue;
      add(variant.hash, made.bytes);
      if (!variant.opacity_hash.empty() && made.opacity != nullptr) add(variant.opacity_hash, made.opacity);
      break;
    }
  }
}

}  // namespace rs_mirror_impl

using namespace rs_mirror_impl;

inline bool Mirror::dynamic_hashes_read() const {
  return dynamic_hash_readers_ || v11_.stale_dynamic_frame != 0;
}

inline bool Mirror::omit_op_matches(const char *op, std::uint64_t frame) const {
  return !omit_op_.empty() && frame >= omit_from_frame_ && omit_op_ == op;
}

inline bool Mirror::dropped_identity(const char *op, std::uint64_t frame) {
  if (omit_op_matches(op, frame)) {
    ++stats_.dropped_omit_op;
    return true;
  }
  ++epoch_;
  return false;
}

inline void Mirror::count_refs(const Command &command, bool retain) {
  if (command.has_tex && names_texture(command)) {
    refs_.textures.count(command.tex, retain);
  }
  if (command.kind == CommandKind::AddMesh) {
    refs_.meshes.count(command.mesh, retain);
  } else if (command.kind == CommandKind::AddMultimesh) {
    refs_.multimeshes.count(command.multimesh, retain);
  } else if (command.kind == CommandKind::AddParticles) {
    refs_.particles.count(command.particles, retain);
  }
}

inline void Mirror::count_refs(const SharedVector<Command> &commands, bool retain) {
  for (const Command &command : commands) {
    count_refs(command, retain);
  }
}

inline void Mirror::count_refs(const Param &param, bool retain) {
  if (param.has_tex) {
    refs_.textures.count(param.tex, retain);
  }
}

inline void Mirror::count_refs(const Item &item, bool retain) {
  count_refs(item.state.commands, retain);
  for (const auto &param : item.instance_params) {
    count_refs(param.second, retain);
  }
}

// A canvas texture names its diffuse, a live proxy its target. Both depend on `kind`, so a change
// of kind or status is a change of reference too.
inline void Mirror::count_refs(const Texture &texture, bool retain) {
  if (texture.kind == TextureKind::Canvas) {
    if (texture.has_diffuse) {
      refs_.textures.count(texture.diffuse_id, retain);
    }
  } else if (texture.kind == TextureKind::Proxy && texture.status != TextureStatus::Freed &&
             texture.has_target) {
    refs_.textures.count(texture.target_id, retain);
  }
}

inline void Mirror::count_refs(const Material &material, bool retain) {
  for (const auto &param : material.params) {
    if (param.second.ok) {
      count_refs(param.second.param, retain);
    }
  }
}

inline void Mirror::count_refs(const Shader &shader, bool retain) {
  for (const auto &ref : shader.default_textures) {
    refs_.textures.count(ref.second, retain);
  }
}

inline void Mirror::count_refs(const Multimesh &mm, bool retain) {
  if (!mm.freed && !mm.unknown_mesh && mm.mesh_id != 0) {
    refs_.meshes.count(mm.mesh_id, retain);
  }
}

inline void Mirror::count_refs(const Particles &p, bool retain) {
  if (p.freed) {
    return;
  }
  for (std::size_t k = 0; k < p.pass_ids.size(); ++k) {
    if (!p.pass_unknown[k] && p.pass_ids[k] != 0) {
      refs_.meshes.count(p.pass_ids[k], retain);
    }
  }
  if (!p.unknown_sub && p.sub_id != 0) {
    refs_.particles.count(p.sub_id, retain);
  }
}

inline void Mirror::retire_texture(std::uint32_t id) {
  Texture *found = textures_.mut(id);
  if (found == nullptr) {
    return;
  }
  Texture &texture = *found;
  if (texture.rid != 0) {
    texture_by_rid_.erase(texture.rid);
    texture.rid = 0;
  }
  unresolved_untried_.erase(id);  // VS2: a retired proxy is no longer routed
  proxy_uses_.erase(id);
  if (!texture_referenced(id)) {
    invalidate_live_basis(texture);
    astc_pending_.erase(id);
    for (const Generated &made : texture.generated) live_basis_stats_.pending_fallback += made.pending;
    count_refs(texture, false);
    textures_.erase(id);
    return;
  }
  count_refs(texture, false);  // a tombstone names nothing itself
  // D11: a tombstone keeps its id and version; a receiver draws its commands with RID().
  texture.status = TextureStatus::Freed;
  texture.has_reason = false;
  // render-stream.md "Textures and variants" field table: a freed canvas entry's `canvas` is null on the wire,
  // so its tombstone names no diffuse. Drop the link too: the derived unsupported-texture rule and
  // tombstone retention read only what a receiver can see.
  texture.has_diffuse = false;
  texture.diffuse_id = 0;
  texture.bytes.reset();
  texture.job.reset();
  reset_basis(&texture);
}

inline bool Mirror::resolve_pending(Texture *texture) {
  if (texture->pending_version == 0 || texture->job != nullptr) {
    return false;
  }
  const bool same = texture->pending_version == texture->version;
  texture->pending_version = 0;
  if (!same) {
    return false;  // the content changed meanwhile: the version already moved past the pending one
  }
  if (texture->kind == TextureKind::Image && texture->status == TextureStatus::Ok) {
    texture->version += 1;  // the recovery from delivery-pending is a new version
    return true;
  }
  return false;
}

inline Mirror::Item *Mirror::geometry_item(std::uint64_t rid, const char *op, std::uint64_t frame) {
  if (dropped(op, frame)) {
    return nullptr;
  }
  return item_for(rid, op, frame);
}

inline void Mirror::multimesh_moved(Multimesh *mm, MultimeshCall *out) {
  ++epoch_;
  ++mm->version;
  out->changed = true;
  out->version = mm->version;
}

inline void Mirror::particles_moved(Particles *p, ParticlesCall *out) {
  ++epoch_;
  ++p->version;
  out->changed = true;
  out->version = p->version;
}

inline std::uint32_t Mirror::read_through(std::uint32_t id) const {
  const Texture *t = textures_.find(id);
  if (t != nullptr && t->kind == TextureKind::Proxy && t->status == TextureStatus::Ok &&
      t->has_target) {
    return t->target_id;
  }
  return id;
}

}  // namespace rs
}  // namespace grc

#pragma GCC visibility pop
