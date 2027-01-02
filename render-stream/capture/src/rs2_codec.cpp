#include "rs2_codec.h"
#include "rs_rigid3d_materials.h"
#include "rs_rigid3d_scene.h"

#include "rs2_diff.h"

#include "rs_json_number.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstring>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace grc {
namespace rs2 {

namespace {

// ----------------------------------------------------------------- bytes
//
// Append little-endian fields to a record whose capacity was reserved once.
void put_u32le(std::vector<std::uint8_t> &out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
  }
}

void put_bytes(std::vector<std::uint8_t> &out, const void *data, std::size_t size) {
  if (size != 0) {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    out.insert(out.end(), bytes, bytes + size);
  }
}

// f32 (IEEE 754 binary32), i32 (two's complement) and f64 (binary64) blocks are the
// values' little-endian bytes, so a little-endian host copies them directly.
template <typename T>
void put_values_le(std::vector<std::uint8_t> &out, std::span<const T> values) {
  if constexpr (std::endian::native == std::endian::little) {
    put_bytes(out, values.data(), values.size_bytes());
  } else {
    for (const T &value : values) {
      std::uint8_t raw[sizeof(T)];
      std::memcpy(raw, &value, sizeof(T));
      out.insert(out.end(), std::rbegin(raw), std::rend(raw));
    }
  }
}

// The record is assembled before its source arrays go out of scope. Borrow them so
// forming the block table does not copy the payloads.
enum class BlockKind { F32, U8, I32, F64 };

struct BlockPayload {
  BlockKind kind = BlockKind::F32;
  std::span<const float> floats;
  std::span<const std::uint8_t> bytes;
  std::span<const std::int32_t> ints;
  std::span<const double> doubles;
};

BlockPayload f32_payload(std::span<const float> values) {
  return {BlockKind::F32, values, {}, {}, {}};
}

BlockPayload u8_payload(std::span<const std::uint8_t> values) {
  return {BlockKind::U8, {}, values, {}, {}};
}

BlockPayload i32_payload(std::span<const std::int32_t> values) {
  return {BlockKind::I32, {}, {}, values, {}};
}

BlockPayload f64_payload(std::span<const double> values) {
  return {BlockKind::F64, {}, {}, {}, values};
}

std::size_t payload_size(const BlockPayload &block) {
  switch (block.kind) {
  case BlockKind::F32: return block.floats.size() * sizeof(float);
  case BlockKind::U8: return block.bytes.size();
  case BlockKind::I32: return block.ints.size() * sizeof(std::int32_t);
  case BlockKind::F64: return block.doubles.size() * sizeof(double);
  }
  return 0;
}

std::vector<std::uint8_t> assemble_record(const std::string &meta,
                                           std::span<const BlockPayload> blocks) {
  std::size_t body = 4 + meta.size() + 4;
  for (const BlockPayload &block : blocks) {
    body += 4 + payload_size(block);
  }
  std::vector<std::uint8_t> record;
  record.reserve(4 + body);
  put_u32le(record, static_cast<std::uint32_t>(body));
  put_u32le(record, static_cast<std::uint32_t>(meta.size()));
  put_bytes(record, meta.data(), meta.size());
  put_u32le(record, static_cast<std::uint32_t>(blocks.size()));
  for (const BlockPayload &block : blocks) {
    put_u32le(record, static_cast<std::uint32_t>(payload_size(block)));
    switch (block.kind) {
    case BlockKind::F32: put_values_le(record, block.floats); break;
    case BlockKind::U8: put_bytes(record, block.bytes.data(), block.bytes.size()); break;
    case BlockKind::I32: put_values_le(record, block.ints); break;
    case BlockKind::F64: put_values_le(record, block.doubles); break;
    }
  }
  return record;
}

// ------------------------------------------------------------- canonical JSON

// Escaped into a local buffer and appended in pieces: a std::string append per byte is a library
// call per byte.
void append_json_string(std::string &out, std::string_view value) {
  char buf[256];
  std::size_t n = 0;
  buf[n++] = '"';
  for (unsigned char c : value) {
    if (n + 3 > sizeof(buf)) {  // room for an escape and the closing quote
      out.append(buf, n);
      n = 0;
    }
    if (c == '"' || c == '\\') {
      buf[n++] = '\\';
      buf[n++] = static_cast<char>(c);
    } else {
      buf[n++] = c >= 0x20 && c <= 0x7E ? static_cast<char>(c) : '?';
    }
  }
  buf[n++] = '"';
  out.append(buf, n);
}

void append_json_optional_string(std::string &out, bool present, const std::string &value) {
  if (present) {
    append_json_string(out, value);
  } else {
    out += "null";
  }
}

template <typename T>
void append_json_int(std::string &out, T value) {
  char buf[24];
  const char *end = std::to_chars(buf, buf + sizeof(buf), value).ptr;
  out.append(buf, static_cast<std::size_t>(end - buf));
}

void append_json_bool(std::string &out, bool value) { out += value ? "true" : "false"; }

// Spell the exact binary64 widening as ECMAScript Number::toString would. One portable
// formatter on every platform: floating-point std::to_chars needs macOS 13.3 and, linked
// statically into the Windows DLL, pulls in libc++'s formatting tables.
void append_json_float(std::string &out, float value) {
  rs::append_ecmascript_number_portable(out, static_cast<double>(value));
}

void append_json_string_array(std::string &out, const std::vector<std::string> &values) {
  out.push_back('[');
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) {
      out.push_back(',');
    }
    append_json_string(out, values[i]);
  }
  out.push_back(']');
}

template <typename T>
void append_json_id_array(std::string &out, const std::vector<T> &values) {
  char buf[256];
  std::size_t n = 0;
  buf[n++] = '[';
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (n + 24 > sizeof(buf)) {  // room for a comma, a 64-bit integer and the closing bracket
      out.append(buf, n);
      n = 0;
    }
    if (i != 0) {
      buf[n++] = ',';
    }
    n = static_cast<std::size_t>(std::to_chars(buf + n, buf + sizeof(buf), values[i]).ptr - buf);
  }
  buf[n++] = ']';
  out.append(buf, n);
}

std::vector<std::string> sorted_copy(const std::vector<std::string> &values) {
  std::vector<std::string> copy = values;
  std::sort(copy.begin(), copy.end());
  return copy;
}

using BlockDescriptor = std::tuple<const char *, const char *, std::size_t>;

void append_blocks_descriptor(std::string &out, std::span<const BlockDescriptor> blocks) {
  out += "\"blocks\":[";
  for (std::size_t i = 0; i < blocks.size(); ++i) {
    if (i != 0) {
      out.push_back(',');
    }
    out += "{\"name\":";
    append_json_string(out, std::get<0>(blocks[i]));
    out += ",\"type\":\"";
    out += std::get<1>(blocks[i]);
    out += "\",\"count\":";
    append_json_int(out, std::get<2>(blocks[i]));
    out += "}";
  }
  out += "]";
}

void append_blocks_descriptor(std::string &out, std::initializer_list<BlockDescriptor> blocks) {
  append_blocks_descriptor(out, std::span<const BlockDescriptor>(blocks.begin(), blocks.size()));
}

// adopted_content is null for a created entry.
void append_json_adopted_content(std::string &out, AdoptedContent v) {
  switch (v) {
  case AdoptedContent::None: out += "null"; return;
  case AdoptedContent::Current: out += "\"current\""; return;
  case AdoptedContent::Creation: out += "\"creation\""; return;
  }
  out += "null";
}

// `param_f64` takes the shading of a canvas2d entry, in the table order of the listed textures.
void append_canvas_texture(std::string &out, const TextureEntry &t, std::vector<double> &param_f64) {
  out += ",\"canvas\":";
  if (!t.has_canvas) {
    out += "null";
    return;
  }
  out += "{\"diffuse\":";
  if (t.canvas.has_diffuse) {
    append_json_int(out, t.canvas.diffuse);
  } else {
    out += "null";
  }
  out += ",\"filter\":";
  append_json_string(out, to_wire(t.canvas.filter));
  out += ",\"repeat\":";
  append_json_string(out, to_wire(t.canvas.repeat));
  if (t.canvas.has_maps) {
    const auto map = [&](const char *key, std::uint32_t id) {
      out += key;
      if (id != 0) {
        append_json_int(out, id);
      } else {
        out += "null";
      }
    };
    map(",\"normal\":", t.canvas.normal);
    map(",\"specular\":", t.canvas.specular);
    out += ",\"f\":";
    append_json_int(out, static_cast<std::int64_t>(param_f64.size()));
    param_f64.insert(param_f64.end(), t.canvas.shading.begin(), t.canvas.shading.end());
  }
  out += "}";
}

// render-stream.md "Meshes": appends one mesh entry's JSON, pushing its custom AABB (when
// present) onto `mesh_f32` and recording the resulting offset as "f" -- the same running-offset
// pattern cmd_f32/"f" uses for commands, except here the stride is fixed (0 or 6 floats) rather
// than kind-dependent.
//
// The mesh entry places `u8` right after
// `f`. A dynamic `ok` mesh writes `hash: null` per surface and, unless `bodies_held`, appends its
// surface bodies (in surface order) to `mesh_u8`, recording the running offset as `u8`. Every
// other entry (static, unsupported, freed) writes `"u8":null`.
void append_mesh_entry(std::string &out, const MeshEntry &mesh, std::vector<float> &mesh_f32,
                       std::vector<std::uint8_t> &mesh_u8, bool bodies_held) {
  const bool dynamic = mesh.dynamic && mesh.status == MeshStatus::Ok;
  out += "{\"id\":";
  append_json_int(out, mesh.id);
  // origin may be "adopted"; adopted_content follows it.
  out += ",\"origin\":";
  append_json_string(out, to_wire(mesh.origin));
  out += ",\"adopted_content\":";
  append_json_adopted_content(out, mesh.adopted_content);
  out += ",\"status\":";
  append_json_string(out, to_wire(mesh.status));
  out += ",\"reason\":";
  if (mesh.has_reason) {
    append_json_string(out, to_wire(mesh.reason));
  } else {
    out += "null";
  }
  out += ",\"version\":";
  append_json_int(out, mesh.version);
  out += ",\"f\":";
  if (mesh.has_aabb) {
    append_json_int(out, mesh_f32.size());
    mesh_f32.insert(mesh_f32.end(), mesh.custom_aabb.begin(), mesh.custom_aabb.end());
  } else {
    out += "null";
  }
  out += ",\"u8\":";
  if (dynamic && !bodies_held) {
    append_json_int(out, mesh_u8.size());
    for (const MeshSurface &s : mesh.surfaces) {
      if (s.body != nullptr) {
        mesh_u8.insert(mesh_u8.end(), s.body->begin(), s.body->end());
      }
    }
  } else {
    out += "null";
  }
  out += ",\"surfaces\":[";
  for (std::size_t i = 0; i < mesh.surfaces.size(); ++i) {
    if (i != 0) {
      out += ",";
    }
    const MeshSurface &s = mesh.surfaces[i];
    out += "{\"hash\":";
    if (dynamic) {
      out += "null";
    } else {
      append_json_string(out, s.hash);
    }
    out += ",\"payload_bytes\":";
    // A dynamic surface names its inline body length when it has a body.
    append_json_int(out, dynamic && s.body != nullptr ? s.body->size() : s.payload_bytes);
    out += ",\"primitive\":";
    append_json_string(out, to_wire(s.primitive));
    out += ",\"format\":";
    append_json_int(out, s.format);
    out += ",\"vertex_count\":";
    append_json_int(out, s.vertex_count);
    out += ",\"index_count\":";
    append_json_int(out, s.index_count);
    out += "}";
  }
  out += "]}";
}

void append_texture_variants(std::string &out, const std::vector<TextureVariant> &variants) {
  out += ",\"variants\":[";
  for (std::size_t i = 0; i < variants.size(); ++i) {
    const TextureVariant &v = variants[i];
    out += i == 0 ? "{\"encoding\":" : ",{\"encoding\":";
    append_json_string(out, to_wire(v.encoding));
    out += ",\"hash\":";
    append_json_string(out, v.hash);
    out += ",\"payload_bytes\":";
    append_json_int(out, v.payload_bytes);
    out += ",\"format\":";
    append_json_optional_string(out, v.has_format, v.format);
    out += ",\"params\":";
    append_json_optional_string(out, v.has_params, v.params);
    const bool opacity_allowed =
        v.encoding != VariantEncoding::Etc1s;
    if (opacity_allowed && !v.opacity_hash.empty()) {
      out += ",\"opacity\":{\"hash\":";
      append_json_string(out, v.opacity_hash);
      out += ",\"payload_bytes\":";
      append_json_int(out, v.opacity_payload_bytes);
      out += "}";
    }
    out += "}";
  }
  out += "]";
}

void append_texture_entry(std::string &out, const TextureEntry &t, std::vector<double> &param_f64) {
  out += "{\"id\":";
  append_json_int(out, t.id);
  out += ",\"origin\":";
  append_json_string(out, to_wire(t.origin));
  out += ",\"adopted_content\":";
  append_json_adopted_content(out, t.adopted_content);
  out += ",\"kind\":";
  append_json_string(out, to_wire(t.kind));
  out += ",\"status\":";
  append_json_string(out, to_wire(t.status));
  out += ",\"reason\":";
  if (t.has_reason) {
    append_json_string(out, to_wire(t.reason));
  } else {
    out += "null";
  }
  out += ",\"version\":";
  append_json_int(out, t.version);
  out += ",\"hash\":";
  append_json_optional_string(out, t.has_hash, t.hash);
  out += ",\"format\":";
  append_json_optional_string(out, t.has_format, t.format);
  // source_format, right after format.
  out += ",\"source_format\":";
  append_json_optional_string(out, t.has_source_format, t.source_format);
  out += ",\"width\":";
  append_json_int(out, t.width);
  out += ",\"height\":";
  append_json_int(out, t.height);
  out += ",\"mipmaps\":";
  append_json_bool(out, t.mipmaps);
  out += ",\"payload_bytes\":";
  append_json_int(out, t.payload_bytes);
  // render-stream.md "Textures and variants": variants, right after payload_bytes.
  append_texture_variants(out, t.variants);
  if (t.pending_astc || t.pending_astc4096) {
    out += ",\"pending\":\"";
    if (t.pending_astc) out += t.pending_astc4096 ? "astc," : "astc";
    if (t.pending_astc4096) out += "astc4096";
    out += "\"";
  }
  if (t.size_override_w != 0) {
    // render-stream.md "Textures and variants": optional, after variants and before canvas.
    out += ",\"size_override\":[";
    append_json_int(out, t.size_override_w);
    out += ",";
    append_json_int(out, t.size_override_h);
    out += "]";
  }
  if (t.kind == TextureKind::Viewport) {
    // render-stream.md "Non-root viewports": the kind key, after variants and before canvas.
    out += ",\"viewport\":";
    append_json_int(out, t.viewport);
  } else if (t.kind == TextureKind::Proxy) {
    out += ",\"target\":";
    if (t.has_target) {
      append_json_int(out, t.target);
    } else {
      out += "null";
    }
  }
  append_canvas_texture(out, t, param_f64);
  out += "}";
}

// render-stream.md "Non-root viewports": one viewport entry in spec key order. Its floats go
// to `viewport_f32`: the global canvas transform (6), then 6 per `canvases` row; `f` is the
// running float count.
void append_viewport_entry(std::string &out, const ViewportEntry &v,
                           std::vector<float> &viewport_f32) {
  out += "{\"id\":";
  append_json_int(out, v.id);
  out += ",\"origin\":";
  append_json_string(out, to_wire(v.origin));
  out += ",\"parent\":";
  if (v.has_parent) {
    append_json_int(out, v.parent);
  } else {
    out += "null";
  }
  out += ",\"active\":";
  append_json_bool(out, v.active);
  out += ",\"active_seq\":";
  append_json_int(out, v.active_seq);
  out += ",\"size\":[";
  append_json_int(out, v.size_w);
  out += ",";
  append_json_int(out, v.size_h);
  out += "],\"transparent\":";
  append_json_bool(out, v.transparent);
  out += ",\"update\":";
  append_json_string(out, to_wire(v.update));
  out += ",\"once_seq\":";
  append_json_int(out, v.once_seq);
  out += ",\"clear\":";
  append_json_string(out, to_wire(v.clear));
  out += ",\"clear_seq\":";
  append_json_int(out, v.clear_seq);
  out += ",\"disable_2d\":";
  append_json_bool(out, v.disable_2d);
  out += ",\"renders_3d\":";
  append_json_bool(out, v.renders_3d);
  out += ",\"hdr_2d\":";
  append_json_bool(out, v.hdr_2d);
  out += ",\"msaa_2d\":";
  append_json_int(out, static_cast<int>(v.msaa_2d));
  out += ",\"canvas_cull_mask\":";
  append_json_int(out, v.canvas_cull_mask);
  out += ",\"default_texture_filter\":";
  append_json_string(out, to_wire(v.default_texture_filter));
  out += ",\"default_texture_repeat\":";
  append_json_string(out, to_wire(v.default_texture_repeat));
  out += ",\"snap_2d\":[";
  append_json_bool(out, v.snap_2d_transforms);
  out += ",";
  append_json_bool(out, v.snap_2d_vertices);
  out += "],\"canvases\":[";
  for (std::size_t i = 0; i < v.canvases.size(); ++i) {
    if (i != 0) {
      out += ",";
    }
    out += "[";
    append_json_int(out, v.canvases[i].canvas);
    out += ",";
    append_json_int(out, v.canvases[i].layer);
    out += ",";
    append_json_int(out, v.canvases[i].sublayer);
    out += "]";
  }
  out += "],\"f\":";
  append_json_int(out, viewport_f32.size());
  out += "}";
  viewport_f32.insert(viewport_f32.end(), v.global_xform.begin(), v.global_xform.end());
  for (const ViewportCanvasRow &row : v.canvases) {
    viewport_f32.insert(viewport_f32.end(), row.xform.begin(), row.xform.end());
  }
}

// render-stream.md "Shaders and materials": appends one <param> object, pushing its floats onto
// `param_f64` and recording the resulting offset as "f" -- the same running-offset pattern
// cmd_f32/mesh_f32 use, but over param_f64 and across BOTH materials (table order) and items
// (item order), since "f" is one running offset shared by the whole transaction
void append_param_entry(std::string &out, const Param &p, std::vector<double> &param_f64) {
  out += "{\"name\":";
  append_json_string(out, p.name);
  out += ",\"type\":";
  append_json_string(out, to_wire(p.type));
  out += ",\"n\":";
  append_json_int(out, p.n);
  out += ",\"tex\":";
  if (p.has_tex) {
    append_json_int(out, p.tex);
  } else {
    out += "null";
  }
  out += ",\"f\":";
  append_json_int(out, param_f64.size());
  out += "}";
  param_f64.insert(param_f64.end(), p.floats.begin(), p.floats.end());
}

// render-stream.md "Shaders and materials".
void append_shader_entry(std::string &out, const ShaderEntry &s) {
  out += "{\"id\":";
  append_json_int(out, s.id);
  out += ",\"origin\":";
  append_json_string(out, to_wire(s.origin));
  out += ",\"status\":";
  append_json_string(out, to_wire(s.status));
  out += ",\"reason\":";
  if (s.has_reason) {
    append_json_string(out, to_wire(s.reason));
  } else {
    out += "null";
  }
  out += ",\"version\":";
  append_json_int(out, s.version);
  out += ",\"mode\":";
  if (s.has_mode) {
    append_json_string(out, to_wire(s.mode));
  } else {
    out += "null";
  }
  out += ",\"source\":";
  if (s.has_source) {
    append_json_string(out, to_wire(s.source));
  } else {
    out += "null";
  }
  out += ",\"hash\":";
  append_json_optional_string(out, s.has_hash, s.hash);
  out += ",\"payload_bytes\":";
  append_json_int(out, s.payload_bytes);
  out += ",\"builtin\":";
  if (s.has_ppm) {
    const BuiltinParticleProcessMaterial &b = s.ppm;
    out += "{\"kind\":\"particle_process_material\",\"emission_shape\":";
    append_json_string(out, ppm_emission_shape_wire(b.emission_shape));
    out += ",\"particle_flags\":[";
    bool first = true;
    for (int i = 0; i < kPpmFlagCount; ++i) {
      if ((b.particle_flags >> i) & 1u) {
        out += first ? "" : ",";
        first = false;
        append_json_string(out, ppm_flag_wire(i));
      }
    }
    out += "],\"textures\":[";
    first = true;
    for (int i = 0; i < kPpmParamCount; ++i) {
      if ((b.textures >> i) & 1u) {
        out += first ? "" : ",";
        first = false;
        append_json_string(out, ppm_param_wire(i));
      }
    }
    out += "],\"color_ramp\":";
    append_json_bool(out, b.color_ramp);
    out += ",\"color_initial_ramp\":";
    append_json_bool(out, b.color_initial_ramp);
    out += ",\"alpha_curve\":";
    append_json_bool(out, b.alpha_curve);
    out += ",\"emission_curve\":";
    append_json_bool(out, b.emission_curve);
    out += ",\"velocity_limit_curve\":";
    append_json_bool(out, b.velocity_limit_curve);
    out += ",\"orbit_velocity_curve_xyz\":";
    append_json_bool(out, b.orbit_velocity_curve_xyz);
    out += ",\"emission_color_texture\":";
    append_json_bool(out, b.emission_color_texture);
    out += ",\"sub_emitter\":";
    append_json_string(out, ppm_sub_emitter_wire(b.sub_emitter));
    out += ",\"attractor\":";
    append_json_bool(out, b.attractor);
    out += ",\"collision\":";
    append_json_string(out, ppm_collision_wire(b.collision));
    out += ",\"collision_scale\":";
    append_json_bool(out, b.collision_scale);
    out += ",\"turbulence\":";
    append_json_bool(out, b.turbulence);
    out += "}";
  } else if (s.has_builtin) {
    out += "{\"kind\":\"canvas_item_material\",\"blend_mode\":";
    append_json_string(out, to_wire(s.builtin.blend_mode));
    out += ",\"light_mode\":";
    append_json_string(out, to_wire(s.builtin.light_mode));
    out += ",\"particles_animation\":";
    append_json_bool(out, s.builtin.particles_animation);
    out += "}";
  } else {
    out += "null";
  }
  out += ",\"uses\":[";
  for (std::size_t i = 0; i < s.uses.size(); ++i) {
    if (i != 0) {
      out += ",";
    }
    append_json_string(out, to_wire(s.uses[i]));
  }
  out += "]";
  out += ",\"default_textures\":[";
  for (std::size_t i = 0; i < s.default_textures.size(); ++i) {
    if (i != 0) {
      out += ",";
    }
    const DefaultTextureRef &d = s.default_textures[i];
    out += "{\"name\":";
    append_json_string(out, d.name);
    out += ",\"index\":";
    append_json_int(out, d.index);
    out += ",\"tex\":";
    append_json_int(out, d.tex);
    out += "}";
  }
  out += "]}";
}

// render-stream.md "Shaders and materials".
void append_material_entry(std::string &out, const MaterialEntry &m, std::vector<double> &param_f64) {
  out += "{\"id\":";
  append_json_int(out, m.id);
  out += ",\"origin\":";
  append_json_string(out, to_wire(m.origin));
  out += ",\"status\":";
  append_json_string(out, to_wire(m.status));
  out += ",\"reason\":";
  if (m.has_reason) {
    append_json_string(out, to_wire(m.reason));
  } else {
    out += "null";
  }
  out += ",\"version\":";
  append_json_int(out, m.version);
  out += ",\"shader\":";
  if (m.has_shader) {
    append_json_int(out, m.shader);
  } else {
    out += "null";
  }
  out += ",\"params\":[";
  for (std::size_t i = 0; i < m.params.size(); ++i) {
    if (i != 0) {
      out += ",";
    }
    append_param_entry(out, m.params[i], param_f64);
  }
  out += "]}";
}

// render-stream.md "Canvases and items": the two back-buffer keys, right after instance_params, each a
// non-null object claiming its floats from `backbuffer_f32` at the running offset "f".
void append_backbuffer_state(std::string &out, const ItemState &item,
                             std::vector<float> &backbuffer_f32) {
  out += ",\"canvas_group\":";
  if (item.canvas_group.mode == CanvasGroupMode::Disabled) {
    out += "null";
  } else {
    out += "{\"mode\":";
    append_json_string(out, to_wire(item.canvas_group.mode));
    out += ",\"fit_empty\":";
    append_json_bool(out, item.canvas_group.fit_empty);
    out += ",\"blur_mipmaps\":";
    append_json_bool(out, item.canvas_group.blur_mipmaps);
    out += ",\"f\":";
    append_json_int(out, backbuffer_f32.size());
    out += "}";
    backbuffer_f32.push_back(item.canvas_group.clear_margin);
    backbuffer_f32.push_back(item.canvas_group.fit_margin);
  }
  out += ",\"copy_to_backbuffer\":";
  if (!item.copy_to_backbuffer) {
    out += "null";
  } else {
    out += "{\"f\":";
    append_json_int(out, backbuffer_f32.size());
    out += "}";
    backbuffer_f32.insert(backbuffer_f32.end(), item.copy_to_backbuffer_rect.begin(),
                          item.copy_to_backbuffer_rect.end());
  }
}

// The JSON array of an item's commands, with their floats appended to `cmd_f32` and (/4) their
// indices to `cmd_i32`. Offsets are taken from those blocks' current sizes.
// This is the layout command_list_digest() hashes.
void append_commands(std::string &items_json, const std::vector<Command> &commands,
                     std::vector<float> &cmd_f32, std::vector<std::int32_t> &cmd_i32) {
  items_json += "[";
  for (std::size_t c = 0; c < commands.size(); ++c) {
    if (c != 0) {
      items_json += ",";
    }
    const Command &command = commands[c];
    switch (command.kind) {
    case CommandKind::AddRect:
      items_json += "{\"op\":\"add_rect\",\"aa\":";
      append_json_bool(items_json, command.antialiased);
      items_json += ",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      cmd_f32.insert(cmd_f32.end(), command.rect.begin(), command.rect.end());
      cmd_f32.insert(cmd_f32.end(), command.color.begin(), command.color.end());
      break;
    case CommandKind::AddTextureRect:
      items_json += "{\"op\":\"add_texture_rect\",\"tex\":";
      if (command.has_tex) {
        append_json_int(items_json, command.tex);
      } else {
        items_json += "null";
      }
      items_json += ",\"tile\":";
      append_json_bool(items_json, command.tile);
      items_json += ",\"transpose\":";
      append_json_bool(items_json, command.transpose);
      items_json += ",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      cmd_f32.insert(cmd_f32.end(), command.rect.begin(), command.rect.end());
      cmd_f32.insert(cmd_f32.end(), command.modulate.begin(), command.modulate.end());
      break;
    case CommandKind::AddTextureRectRegion:
      items_json += "{\"op\":\"add_texture_rect_region\",\"tex\":";
      if (command.has_tex) {
        append_json_int(items_json, command.tex);
      } else {
        items_json += "null";
      }
      items_json += ",\"transpose\":";
      append_json_bool(items_json, command.transpose);
      items_json += ",\"clip_uv\":";
      append_json_bool(items_json, command.clip_uv);
      items_json += ",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      cmd_f32.insert(cmd_f32.end(), command.rect.begin(), command.rect.end());
      cmd_f32.insert(cmd_f32.end(), command.src.begin(), command.src.end());
      cmd_f32.insert(cmd_f32.end(), command.modulate.begin(), command.modulate.end());
      break;
    case CommandKind::AddMsdfTextureRectRegion:
      // render-stream.md "Draw commands": 14 floats (rect 4, src 4, modulate 4, px_range, scale).
      items_json += "{\"op\":\"add_msdf_texture_rect_region\",\"tex\":";
      if (command.has_tex) {
        append_json_int(items_json, command.tex);
      } else {
        items_json += "null";
      }
      items_json += ",\"outline\":";
      append_json_int(items_json, command.msdf_outline);
      items_json += ",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      cmd_f32.insert(cmd_f32.end(), command.rect.begin(), command.rect.end());
      cmd_f32.insert(cmd_f32.end(), command.src.begin(), command.src.end());
      cmd_f32.insert(cmd_f32.end(), command.modulate.begin(), command.modulate.end());
      cmd_f32.push_back(command.msdf_px_range);
      cmd_f32.push_back(command.msdf_scale);
      break;
    case CommandKind::AddLine:
      // render-stream.md "Draw commands": 9 floats (from 2, to 2, colour 4, width 1).
      items_json += "{\"op\":\"add_line\",\"aa\":";
      append_json_bool(items_json, command.antialiased);
      items_json += ",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      cmd_f32.insert(cmd_f32.end(), command.line_from.begin(), command.line_from.end());
      cmd_f32.insert(cmd_f32.end(), command.line_to.begin(), command.line_to.end());
      cmd_f32.insert(cmd_f32.end(), command.color.begin(), command.color.end());
      cmd_f32.push_back(command.width);
      break;
    case CommandKind::AddPolyline:
    case CommandKind::AddMultiline:
      // render-stream.md "Draw commands": width 1, points 2n, colours 4 x colors.size().
      items_json += command.kind == CommandKind::AddPolyline ? "{\"op\":\"add_polyline\",\"aa\":"
                                                      : "{\"op\":\"add_multiline\",\"aa\":";
      append_json_bool(items_json, command.antialiased);
      items_json += ",\"n\":";
      append_json_int(items_json, command.points.size());
      items_json += ",\"colors\":";
      append_json_int(items_json, command.colors.size());
      items_json += ",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      cmd_f32.push_back(command.width);
      for (const Point2 &p : command.points) {
        cmd_f32.insert(cmd_f32.end(), p.begin(), p.end());
      }
      for (const Color4 &c : command.colors) {
        cmd_f32.insert(cmd_f32.end(), c.begin(), c.end());
      }
      break;
    case CommandKind::AddCircle:
      // render-stream.md "Draw commands": 7 floats (position 2, radius 1, colour 4).
      items_json += "{\"op\":\"add_circle\",\"aa\":";
      append_json_bool(items_json, command.antialiased);
      items_json += ",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      cmd_f32.insert(cmd_f32.end(), command.circle_position.begin(), command.circle_position.end());
      cmd_f32.push_back(command.circle_radius);
      cmd_f32.insert(cmd_f32.end(), command.color.begin(), command.color.end());
      break;
    case CommandKind::AddPrimitive:
    case CommandKind::AddPolygon:
      // render-stream.md "Draw commands": points 2n, colours 4 x colors.size(), uvs 2 x uvs.size().
      items_json += command.kind == CommandKind::AddPrimitive ? "{\"op\":\"add_primitive\",\"tex\":"
                                                        : "{\"op\":\"add_polygon\",\"tex\":";
      if (command.has_tex) {
        append_json_int(items_json, command.tex);
      } else {
        items_json += "null";
      }
      items_json += ",\"n\":";
      append_json_int(items_json, command.points.size());
      items_json += ",\"colors\":";
      append_json_int(items_json, command.colors.size());
      items_json += ",\"uvs\":";
      append_json_int(items_json, command.uvs.size());
      items_json += ",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      for (const Point2 &p : command.points) {
        cmd_f32.insert(cmd_f32.end(), p.begin(), p.end());
      }
      for (const Color4 &c : command.colors) {
        cmd_f32.insert(cmd_f32.end(), c.begin(), c.end());
      }
      for (const Point2 &uv : command.uvs) {
        cmd_f32.insert(cmd_f32.end(), uv.begin(), uv.end());
      }
      break;
    case CommandKind::AddTriangleArray:
      // render-stream.md "Draw commands": cmd_f32 as add_primitive; indices (int32) in cmd_i32.
      items_json += "{\"op\":\"add_triangle_array\",\"tex\":";
      if (command.has_tex) {
        append_json_int(items_json, command.tex);
      } else {
        items_json += "null";
      }
      items_json += ",\"n\":";
      append_json_int(items_json, command.points.size());
      items_json += ",\"colors\":";
      append_json_int(items_json, command.colors.size());
      items_json += ",\"uvs\":";
      append_json_int(items_json, command.uvs.size());
      items_json += ",\"indices\":";
      append_json_int(items_json, command.indices.size());
      items_json += ",\"count\":";
      append_json_int(items_json, command.triangle_count);
      items_json += ",\"i\":";
      append_json_int(items_json, cmd_i32.size());
      items_json += ",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      for (const Point2 &p : command.points) {
        cmd_f32.insert(cmd_f32.end(), p.begin(), p.end());
      }
      for (const Color4 &c : command.colors) {
        cmd_f32.insert(cmd_f32.end(), c.begin(), c.end());
      }
      for (const Point2 &uv : command.uvs) {
        cmd_f32.insert(cmd_f32.end(), uv.begin(), uv.end());
      }
      cmd_i32.insert(cmd_i32.end(), command.indices.begin(), command.indices.end());
      break;
    case CommandKind::AddNinePatch:
      // render-stream.md "Draw commands": rect 4, source 4, margin tl 2, margin br 2, modulate 4.
      items_json += "{\"op\":\"add_nine_patch\",\"tex\":";
      if (command.has_tex) {
        append_json_int(items_json, command.tex);
      } else {
        items_json += "null";
      }
      items_json += ",\"x_axis\":";
      append_json_string(items_json, to_wire(command.x_axis));
      items_json += ",\"y_axis\":";
      append_json_string(items_json, to_wire(command.y_axis));
      items_json += ",\"draw_center\":";
      append_json_bool(items_json, command.draw_center);
      items_json += ",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      cmd_f32.insert(cmd_f32.end(), command.rect.begin(), command.rect.end());
      cmd_f32.insert(cmd_f32.end(), command.src.begin(), command.src.end());
      cmd_f32.insert(cmd_f32.end(), command.np_margin_tl.begin(), command.np_margin_tl.end());
      cmd_f32.insert(cmd_f32.end(), command.np_margin_br.begin(), command.np_margin_br.end());
      cmd_f32.insert(cmd_f32.end(), command.modulate.begin(), command.modulate.end());
      break;
    case CommandKind::AddMesh:
      // render-stream.md "Draw commands": transform 6, modulate 4.
      items_json += "{\"op\":\"add_mesh\",\"mesh\":";
      append_json_int(items_json, command.mesh);
      items_json += ",\"tex\":";
      if (command.has_tex) {
        append_json_int(items_json, command.tex);
      } else {
        items_json += "null";
      }
      items_json += ",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      cmd_f32.insert(cmd_f32.end(), command.transform.begin(), command.transform.end());
      cmd_f32.insert(cmd_f32.end(), command.modulate.begin(), command.modulate.end());
      break;
    case CommandKind::AddSetTransform:
      // render-stream.md "Draw commands": transform 6 (x.x, x.y, y.x, y.y, origin.x, origin.y).
      items_json += "{\"op\":\"add_set_transform\",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      cmd_f32.insert(cmd_f32.end(), command.transform.begin(), command.transform.end());
      break;
    case CommandKind::AddClipIgnore:
      // render-stream.md "Draw commands": no floats, no "f" key.
      items_json += "{\"op\":\"add_clip_ignore\",\"ignore\":";
      append_json_bool(items_json, command.clip_ignore);
      items_json += "}";
      break;
    case CommandKind::AddMultimesh:
      // no floats, no "f" key.
      items_json += "{\"op\":\"add_multimesh\",\"multimesh\":";
      append_json_int(items_json, command.multimesh);
      items_json += ",\"tex\":";
      if (command.has_tex) {
        append_json_int(items_json, command.tex);
      } else {
        items_json += "null";
      }
      items_json += "}";
      break;
    case CommandKind::AddParticles:
      // render-stream.md "Particles": no floats, no "f" key.
      items_json += "{\"op\":\"add_particles\",\"particles\":";
      append_json_int(items_json, command.particles);
      items_json += ",\"tex\":";
      if (command.has_tex) {
        append_json_int(items_json, command.tex);
      } else {
        items_json += "null";
      }
      items_json += "}";
      break;
    case CommandKind::Unsupported:
      items_json += "{\"op\":\"unsupported\",\"name\":";
      append_json_string(items_json, command.name);
      items_json += ",\"reason\":";
      append_json_string(items_json, to_wire(command.unsupported_reason));
      items_json += "}";
      break;
    }
  }
  items_json += "]";
}

void append_multimesh_tables(std::string &m, const Transaction &transaction,
                             std::vector<float> &mm_f32) {
  // Each entry writes its six custom AABB floats unless freed, then its buffer when sent.
  if (!transaction.multimeshes.empty()) {
    bool perturb = transaction.perturb_instance;
    m += ",\"multimeshes\":[";
    for (std::size_t i = 0; i < transaction.multimeshes.size(); ++i) {
      if (i != 0) {
        m += ",";
      }
      const MultimeshEntry &mm = transaction.multimeshes[i];
      const bool ok = mm.status == MultimeshStatus::Ok;
      const bool held =
          ok && std::binary_search(transaction.multimesh_buffers_held.begin(),
                                   transaction.multimesh_buffers_held.end(), mm.id);
      m += "{\"id\":";
      append_json_int(m, mm.id);
      m += ",\"origin\":";
      append_json_string(m, to_wire(mm.origin));
      m += ",\"status\":";
      append_json_string(m, to_wire(mm.status));
      m += ",\"reason\":";
      if (mm.status == MultimeshStatus::Unsupported && mm.has_reason) {
        append_json_string(m, to_wire(mm.reason));
      } else {
        m += "null";
      }
      m += ",\"version\":";
      append_json_int(m, mm.version);
      m += ",\"mesh\":";
      if (mm.has_mesh && mm.status != MultimeshStatus::Freed) {
        append_json_int(m, mm.mesh);
      } else {
        m += "null";
      }
      m += ",\"format\":";
      append_json_string(m, to_wire(mm.format));
      m += ",\"colors\":";
      append_json_bool(m, mm.colors);
      m += ",\"custom\":";
      append_json_bool(m, mm.custom);
      m += ",\"instances\":";
      append_json_int(m, mm.instances);
      m += ",\"visible\":";
      append_json_int(m, mm.visible);
      m += ",\"aabb_f\":";
      if (mm.status == MultimeshStatus::Freed) {
        m += "null";
      } else {
        append_json_int(m, mm_f32.size());
        mm_f32.insert(mm_f32.end(), mm.custom_aabb.begin(), mm.custom_aabb.end());
      }
      m += ",\"buffer_f\":";
      if (ok && !held) {
        append_json_int(m, mm_f32.size());
        const std::size_t first = mm_f32.size();
        if (mm.buffer != nullptr) {
          mm_f32.insert(mm_f32.end(), mm.buffer->begin(), mm.buffer->end());
        }
        if (perturb && mm_f32.size() > first) {
          mm_f32[first] += 1.0f;  // rule 11: the first buffer float this transaction writes
          perturb = false;
        }
      } else {
        m += "null";
      }
      m += "}";
    }
    m += "]";
  }
  if (!transaction.removed_multimeshes.empty()) {
    m += ",\"removed_multimeshes\":";
    append_json_id_array(m, transaction.removed_multimeshes);
  }
}

void append_particle_tables(std::string &m, const Transaction &transaction,
                            std::vector<float> &pt_f32) {
  // The float block holds particle floats in entry order, followed by floats in emit order.
  if (!transaction.particles.empty()) {
    bool perturb = transaction.perturb_seed;
    m += ",\"particles\":[";
    for (std::size_t i = 0; i < transaction.particles.size(); ++i) {
      if (i != 0) {
        m += ",";
      }
      const ParticlesEntry &p = transaction.particles[i];
      const bool freed = p.status == ParticlesStatus::Freed;
      m += "{\"id\":";
      append_json_int(m, p.id);
      m += ",\"origin\":";
      append_json_string(m, to_wire(p.origin));  // PM7: "adopted" for an adopted emitter
      m += ",\"status\":";
      append_json_string(m, to_wire(p.status));
      m += ",\"reason\":";
      if (p.status == ParticlesStatus::Unsupported && p.has_reason) {
        append_json_string(m, to_wire(p.reason));
      } else {
        m += "null";
      }
      m += ",\"version\":";
      append_json_int(m, p.version);
      m += ",\"mode\":";
      m += p.mode_2d ? "\"2d\"" : "\"3d\"";
      m += ",\"emitting\":";
      append_json_bool(m, p.emitting);
      m += ",\"amount\":";
      append_json_int(m, p.amount);
      m += ",\"one_shot\":";
      append_json_bool(m, p.one_shot);
      m += ",\"fixed_fps\":";
      append_json_int(m, p.fixed_fps);
      m += ",\"interpolate\":";
      append_json_bool(m, p.interpolate);
      m += ",\"fractional_delta\":";
      append_json_bool(m, p.fractional_delta);
      m += ",\"local\":";
      append_json_bool(m, p.local);
      m += ",\"draw_order\":";
      append_json_string(m, particles_draw_order_wire(p.draw_order));
      m += ",\"transform_align\":";
      append_json_string(m, particles_transform_align_wire(p.transform_align));
      m += ",\"trails\":";
      append_json_bool(m, p.trails);
      m += ",\"trail_poses\":";
      append_json_int(m, p.trail_poses);
      m += ",\"seed\":";
      // Sabotage perturb-seed: + 1 on the first entry this transaction writes (mod 2^32).
      append_json_int(m, static_cast<std::uint32_t>(p.seed + (perturb ? 1u : 0u)));
      perturb = false;
      m += ",\"restarts\":";
      append_json_int(m, p.restarts);
      m += ",\"emits\":";
      append_json_int(m, p.emits);
      m += ",\"process_requests\":";
      append_json_int(m, p.process_requests);
      m += ",\"process_material\":";
      if (!freed && p.process_material != 0) {
        append_json_int(m, p.process_material);
      } else {
        m += "null";
      }
      m += ",\"draw_passes\":[";
      if (!freed) {
        for (std::size_t k = 0; k < p.draw_passes.size(); ++k) {
          if (k != 0) {
            m += ",";
          }
          if (p.draw_passes[k] != 0) {
            append_json_int(m, p.draw_passes[k]);
          } else {
            m += "null";
          }
        }
      }
      m += "],\"subemitter\":";
      if (!freed && p.subemitter != 0) {
        append_json_int(m, p.subemitter);
      } else {
        m += "null";
      }
      m += ",\"f\":";
      if (freed || p.floats == nullptr) {
        m += "null";
      } else {
        append_json_int(m, pt_f32.size());
        pt_f32.insert(pt_f32.end(), p.floats->begin(), p.floats->end());
      }
      m += "}";
    }
    m += "]";
  }
  if (!transaction.removed_particles.empty()) {
    m += ",\"removed_particles\":";
    append_json_id_array(m, transaction.removed_particles);
  }
  if (!transaction.particle_emits.empty()) {
    m += ",\"particle_emits\":[";
    for (std::size_t i = 0; i < transaction.particle_emits.size(); ++i) {
      if (i != 0) {
        m += ",";
      }
      const ParticleEmit &e = transaction.particle_emits[i];
      m += "{\"particles\":";
      append_json_int(m, e.particles);
      m += ",\"restarts\":";
      append_json_int(m, e.restarts);
      m += ",\"flags\":";
      append_json_int(m, e.flags);
      m += ",\"f\":";
      append_json_int(m, pt_f32.size());
      m += "}";
      pt_f32.insert(pt_f32.end(), e.floats.begin(), e.floats.end());
    }
    m += "]";
  }
}

}  // namespace

void encode_command_list(const std::vector<Command> &commands, std::string *json,
                         std::vector<float> *cmd_f32, std::vector<std::int32_t> *cmd_i32) {
  append_commands(*json, commands, *cmd_f32, *cmd_i32);
}

std::vector<std::uint8_t> magic(ProtocolVersion) {
  return {kMagicV24.begin(), kMagicV24.end()};
}

std::vector<std::uint8_t> encode_session(const Session &session) {
  std::string m;
  m += "{\"type\":\"session\",\"protocol\":";
  append_json_string(m, kProtocolV24);
  m += ",\"session_id\":";
  append_json_string(m, session.session_id);

  m += ",\"stream\":{\"stream_id\":";
  append_json_string(m, session.stream.stream_id);
  m += ",\"connection\":";
  if (session.stream.has_connection) {
    append_json_int(m, session.stream.connection);
  } else {
    m += "null";
  }
  m += ",\"transport\":";
  append_json_string(m, to_wire(session.stream.transport));
  m += ",\"encoding\":";
  append_json_string(m, to_wire(session.stream.encoding));
  m += "}";

  m += ",\"engine\":{\"version_string\":";
  append_json_string(m, session.engine.version_string);
  m += ",\"sha256\":";
  append_json_string(m, session.engine.sha256);
  m += ",\"display_server\":";
  append_json_string(m, session.engine.display_server);
  m += ",\"rendering_driver\":";
  append_json_string(m, session.engine.rendering_driver);
  m += ",\"rendering_method\":";
  append_json_string(m, session.engine.rendering_method);
  m += "}";

  m += ",\"capture\":{\"calibrator_version\":";
  append_json_int(m, session.capture.calibrator_version);
  m += ",\"hooks_planned\":";
  append_json_string_array(m, sorted_copy(session.capture.hooks_planned));
  m += ",\"hooks_omitted\":";
  append_json_string_array(m, sorted_copy(session.capture.hooks_omitted));
  m += "}";

  m += ",\"viewport\":{\"canvas_cull_mask\":";
  append_json_int(m, session.viewport.canvas_cull_mask);
  m += ",\"root_canvas\":";
  append_json_int(m, session.viewport.root_canvas);
  m += ",\"logical_size\":[";
  append_json_int(m, session.viewport.logical_size[0]);
  m += ",";
  append_json_int(m, session.viewport.logical_size[1]);
  m += "],\"stretch\":{\"mode\":";
  append_json_string(m, to_wire(session.viewport.stretch.mode));
  m += ",\"aspect\":";
  append_json_string(m, to_wire(session.viewport.stretch.aspect));
  m += ",\"scale_mode\":";
  append_json_string(m, to_wire(session.viewport.stretch.scale_mode));
  m += "}";
  m += ",\"stretch_applied_by\":\"receiver\"";
  m += ",\"root_size_policy\":";
  append_json_string(m, to_wire(session.viewport.root_size_policy));
  // render-stream.md "Session record": presentation_size, right after root_size_policy and before
  // host_size_status.
  m += ",\"presentation_size\":[";
  append_json_int(m, session.viewport.presentation_size[0]);
  m += ",";
  append_json_int(m, session.viewport.presentation_size[1]);
  m += "]";
  m += ",\"host_size_status\":";
  append_json_string(m, to_wire(session.viewport.host_size_status));
  m += ",\"host_window_size\":[";
  append_json_int(m, session.viewport.host_window_size[0]);
  m += ",";
  append_json_int(m, session.viewport.host_window_size[1]);
  m += "]";
  // render-stream.md "Session record": font_oversampling and snap_2d, after host_window_size.
  m += ",\"font_oversampling\":";
  append_json_float(m, session.viewport.font_oversampling);
  m += ",\"snap_2d\":{\"transforms\":";
  append_json_bool(m, session.viewport.snap_2d.transforms);
  m += ",\"vertices\":";
  append_json_bool(m, session.viewport.snap_2d.vertices);
  m += "}";
  m += "}";

  m += ",\"resources\":{\"hash\":\"sha256\",";
  // render-stream.md "Session record": "payloads" gains "render-stream-shader/1", sorted ascending:
  // render-stream-mesh/1, render-stream-shader/1, render-stream-texture/1.
  // A rigid3d grant of version 3 or 4 adds its 3D mesh payload, in its sorted place.
  m += "\"payloads\":";
  if (session.rigid3d >= 3) {
    append_json_string_array(m, {kMeshPayloadSchema,
                                 session.rigid3d == 3 ? rs::rigid3d::materials::kMesh3dPayloadSchema
                                                      : rs::rigid3d::scene::kMesh3dPayloadSchema,
                                 kShaderPayloadSchema, kPayloadSchema});
  } else {
    append_json_string_array(m, {kMeshPayloadSchema, kShaderPayloadSchema, kPayloadSchema});
  }
  m += ",\"delivery\":";
  append_json_string(m, to_wire(session.resources.delivery));
  m += ",\"inline_max_bytes\":";
  append_json_int(m, session.resources.inline_max_bytes);
  m += ",\"max_payload_bytes\":";
  append_json_int(m, session.resources.max_payload_bytes);
  m += ",\"permitted_formats\":";
  append_json_string_array(m, sorted_copy(session.resources.permitted_formats));
  m += ",\"fetch\":";
  append_json_string(m, to_wire(session.resources.fetch));
  m += ",\"http_path\":";
  append_json_optional_string(m, session.resources.has_http_path, session.resources.http_path);
  m += ",\"auth\":";
  append_json_string(m, to_wire(session.resources.auth));
  // render-stream.md "Session record": decode, after auth (the end of the resources object).
  m += ",\"decode\":";
  append_json_string(m, to_wire(session.resources.decode));
  // render-stream.md "Session record": texture_delivery, right after decode (the end of resources).
  // (The design text called it resources.delivery, a key /2 already uses for out-of-band.)
  m += ",\"texture_delivery\":{\"mode\":";
  append_json_string(m, session.resources.texture_delivery.mode);
  m += ",\"encoder\":";
  append_json_optional_string(m, session.resources.texture_delivery.has_encoder,
                              session.resources.texture_delivery.encoder);
  m += "}";
  // render-stream.md "Session record": mesh_dynamic, last, right after texture_delivery.
  m += ",\"mesh_dynamic\":{\"mode\":";
  append_json_string(m, to_wire(session.resources.mesh_dynamic.mode));
  m += ",\"frames\":";
  append_json_int(m, session.resources.mesh_dynamic.frames);
  m += ",\"max_bytes\":";
  append_json_int(m, session.resources.mesh_dynamic.max_bytes);
  m += "}";
  m += "}";

  // render-stream.md "Session record": a new "materials" key, right after "resources".
  m += ",\"materials\":{\"shader_policy\":";
  append_json_string(m, to_wire(session.materials.shader_policy));
  m += "}";

  m += ",\"features\":{\"ops\":";
  append_json_string_array(m, session.features.ops);
  m += ",\"item_state\":";
  append_json_string_array(m, session.features.item_state);
  // render-stream.md "Session record": a new "canvas_state" key, right after "item_state".
  m += ",\"canvas_state\":";
  append_json_string_array(m, session.features.canvas_state);
  m += ",\"resources\":";
  append_json_string_array(m, session.features.resources);
  m += ",\"unsupported_resources\":[";
  for (std::size_t i = 0; i < session.features.unsupported_resources.size(); ++i) {
    const UnsupportedResource &u = session.features.unsupported_resources[i];
    m += i == 0 ? "{\"resource\":" : ",{\"resource\":";
    append_json_string(m, u.resource);
    m += ",\"reason\":";
    append_json_string(m, u.reason);
    m += "}";
  }
  m += "]";
  m += ",\"observed_unsupported_ops\":";
  append_json_string_array(m, session.features.observed_unsupported_ops);
  m += ",\"unobserved\":";
  append_json_string_array(m, session.features.unobserved);
  m += ",\"publication\":";
  append_json_string(m, session.features.publication);
  m += "}";

  // render-stream.md "Session record": a new top-level "publication" key, right after "features"
  // -- distinct from features.publication above.
  m += ",\"publication\":{\"mode\":";
  append_json_string(m, to_wire(session.publication.mode));
  m += ",\"target_fps\":";
  if (session.publication.has_target_fps) {
    append_json_int(m, session.publication.target_fps);
  } else {
    m += "null";
  }
  // render-stream.md "Session record": publication gains credit_window, right after target_fps.
  m += ",\"credit_window\":";
  append_json_int(m, session.publication.credit_window);
  m += "}";

  m += ",\"sabotage\":";
  if (session.sabotage.kind == SabotageKind::None) {
    m += "null";
  } else {
    m += "{\"kind\":";
    append_json_string(m, to_wire(session.sabotage.kind));
    m += ",\"frame\":";
    append_json_int(m, session.sabotage.frame);
    m += ",\"op\":";
    if (session.sabotage.has_op) {
      append_json_string(m, session.sabotage.op);
    } else {
      m += "null";
    }
    m += "}";
  }
  // Strict sessions omit the skip policy.
  if (session.unknown_item_policy == UnknownItemPolicy::Skip) {
    m += ",\"unknown_item_policy\":\"skip\"";
  }
  // The adoption key follows unknown_item_policy or sabotage (render-stream.md "Session record").
  m += ",\"adoption\":";
  if (session.adoption.present) {
    m += "{\"mode\":\"arm\",\"frame\":";
    append_json_int(m, session.adoption.frame);
    m += "}";
  } else {
    m += "null";
  }
  // The viewports key follows adoption (render-stream.md "Session record").
  m += ",\"viewports\":";
  append_json_string(m, to_wire(session.viewports));
  if (session.client_tweens) {
    m += ",\"client_tweens\":true";
  }
  if (session.input_echo) {
    m += ",\"input_echo\":true";
  }
  if (session.canvas2d) {
    m += ",\"canvas2d\":{\"version\":";
    append_json_int(m, session.canvas2d->version);
    m += ",\"mipmap_blend\":";
    append_json_string(m, session.canvas2d->mipmap_blend_nearest ? "nearest" : "linear");
    m += ",\"anisotropy\":";
    append_json_int(m, session.canvas2d->anisotropy);
    m += ",\"mipmap_bias\":";
    append_json_float(m, session.canvas2d->mipmap_bias);
    m += "}";
  }
  if (session.rigid3d) {
    m += ",\"rigid3d\":";
    append_json_int(m, session.rigid3d);
    if (session.rigid3d >= 3) {
      m += ",\"missing_resources\":";
      append_json_string(m, session.rigid3d_missing_solid ? "solid" : "omit");
    }
  }
  if (session.loading_previews) {
    m += ",\"loading_previews\":" + session.loading_previews->json;
  }
  if (session.client_flipbooks) {
    m += ",\"client_flipbooks\":true";
  }
  m += ",";
  append_blocks_descriptor(m, {{"clear_color", "f32", 4},
                                {"root_canvas_xform", "f32", 6},
                                {"host_visible_rect", "f32", 4},
                                {"host_final_xform", "f32", 6},
                                {"content_scale_factor", "f32", 1}});
  m += "}";

  const std::array blocks = {
      f32_payload(session.clear_color),
      f32_payload(session.root_canvas_xform),
      f32_payload(session.host_visible_rect),
      f32_payload(session.host_final_xform),
      f32_payload(std::span(&session.content_scale_factor, 1)),
  };
  return assemble_record(m, blocks);
}

static std::vector<std::uint8_t> encode_transaction_impl(
    const Transaction &transaction, const std::vector<BorrowedItemEntry> *borrowed_items,
    const rs::rigid3d::WorldBlock *world) {
  const std::size_t item_count = borrowed_items != nullptr ? borrowed_items->size()
                                                          : transaction.items.size();
  std::string m;
  // Fixed item and canvas metadata accounts for most of a transaction's JSON.
  m.reserve(768 + 384 * item_count + 128 * transaction.canvases.size() +
            256 * transaction.meshes.size());
  m += "{\"type\":\"transaction\",\"seq\":";
  append_json_int(m, transaction.seq);
  m += ",\"frame\":";
  append_json_int(m, transaction.frame);
  if (transaction.t_us) {
    m += ",\"t_us\":";
    append_json_int(m, *transaction.t_us);
  }
  m += ",\"encoding\":";
  append_json_string(m, to_wire(transaction.encoding));
  m += ",\"base_seq\":";
  if (transaction.base_seq.has_value()) {
    append_json_int(m, *transaction.base_seq);
  } else {
    m += "null";
  }
  m += ",\"status\":";
  append_json_string(m, to_wire(transaction.status()));

  m += ",\"failures\":[";
  for (std::size_t i = 0; i < transaction.failures.size(); ++i) {
    if (i != 0) {
      m += ",";
    }
    const Failure &failure = transaction.failures[i];
    m += "{\"reason\":";
    append_json_string(m, to_wire(failure.reason));
    m += ",\"detail\":";
    append_json_string(m, failure.detail);
    m += "}";
  }
  m += "]";

  // A patch inherits the base list when `unsupported` is null.
  const bool unsupported_null =
      transaction.encoding == Encoding::Patch && transaction.unsupported_as_base;
  m += unsupported_null ? ",\"unsupported\":null" : ",\"unsupported\":[";
  for (std::size_t i = 0; !unsupported_null && i < transaction.unsupported.size(); ++i) {
    if (i != 0) {
      m += ",";
    }
    const UnsupportedRef &unsupported = transaction.unsupported[i];
    m += "{\"op\":";
    append_json_string(m, unsupported.op);
    m += ",\"item\":";
    if (unsupported.has_item) {
      append_json_int(m, unsupported.item);
    } else {
      m += "null";
    }
    m += ",\"reason\":";
    append_json_string(m, to_wire(unsupported.reason));
    m += "}";
  }
  if (!unsupported_null) {
    m += "]";
  }

  // Skip sessions report the omissions in each transaction, including patches.
  if (transaction.unknown_items.present) {
    const UnknownItems &unknown = transaction.unknown_items;
    m += ",\"unknown_items\":{\"unknown_rids\":";
    append_json_int(m, unknown.unknown_rids);
    m += ",\"withheld_items\":";
    append_json_int(m, unknown.withheld_items);
    m += ",\"withheld_commands\":";
    append_json_int(m, unknown.withheld_commands);
    m += ",\"unknown_calls\":";
    append_json_int(m, unknown.unknown_calls);
    m += "}";
  }

  m += ",\"default_texture_filter\":";
  append_json_string(m, to_wire(transaction.default_texture_filter));
  m += ",\"default_texture_repeat\":";
  append_json_string(m, to_wire(transaction.default_texture_repeat));

  m += ",\"removed_canvases\":";
  append_json_id_array(m, transaction.removed_canvases);
  m += ",\"removed_items\":";
  append_json_id_array(m, transaction.removed_items);
  m += ",\"removed_textures\":";
  append_json_id_array(m, transaction.removed_textures);
  m += ",\"removed_meshes\":";
  append_json_id_array(m, transaction.removed_meshes);
  // render-stream.md "Shaders and materials": removed_shaders/removed_materials
  // follow removed_meshes, mirroring the mesh table's own position after removed_textures.
  m += ",\"removed_shaders\":";
  append_json_id_array(m, transaction.removed_shaders);
  m += ",\"removed_materials\":";
  append_json_id_array(m, transaction.removed_materials);

  std::vector<float> canvas_f32;
  canvas_f32.reserve(10 * transaction.canvases.size());
  m += ",\"canvases\":[";
  for (std::size_t i = 0; i < transaction.canvases.size(); ++i) {
    if (i != 0) {
      m += ",";
    }
    const CanvasState &canvas = transaction.canvases[i];
    m += "{\"id\":";
    append_json_int(m, canvas.id);
    m += ",\"origin\":";
    append_json_string(m, to_wire(canvas.origin));
    m += ",\"role\":";
    if (canvas.role == CanvasRole::Root) {
      append_json_string(m, "root");
    } else {
      m += "null";
    }
    m += ",\"attached\":";
    append_json_bool(m, canvas.attached);
    // render-stream.md "Canvases and items": layer/sublayer, right after attached and before items.
    m += ",\"layer\":";
    append_json_int(m, canvas.layer);
    m += ",\"sublayer\":";
    append_json_int(m, canvas.sublayer);
    m += ",\"items\":";
    append_json_id_array(m, canvas.items);
    m += "}";
    canvas_f32.insert(canvas_f32.end(), canvas.xform.begin(), canvas.xform.end());
    // render-stream.md "Canvases and items": canvas_f32 grows from 6 to 10 floats per canvas (xform 6,
    // modulate 4).
    canvas_f32.insert(canvas_f32.end(), canvas.modulate.begin(), canvas.modulate.end());
  }
  m += "]";

  std::vector<float> item_f32;
  item_f32.reserve(18 * item_count);
  std::vector<float> cmd_f32;
  std::vector<std::int32_t> cmd_i32;  // new at /4: add_triangle_array's indices
  // render-stream.md "Shaders and materials" (D8 "param-offset"): "f" is a running offset into
  // param_f64 over MATERIALS IN TABLE ORDER FIRST, then items in item order -- so `materials_json`
  // is built (and claims its floats) before the items loop below, even though "materials" is the
  // LAST key in the transaction's JSON (after "shaders"). `m` only gains the pieces built so far
  // (through "canvases"); the material JSON is appended after the items and shaders.
  std::vector<double> param_f64;
  // render-stream.md "Transaction blocks": `f` runs over the items in entry order, within an
  // item canvas_group (2 floats) before copy_to_backbuffer (4 floats).
  std::vector<float> backbuffer_f32;
  std::string materials_json;
  materials_json += ",\"materials\":[";
  for (std::size_t i = 0; i < transaction.materials.size(); ++i) {
    if (i != 0) {
      materials_json += ",";
    }
    append_material_entry(materials_json, transaction.materials[i], param_f64);
  }
  materials_json += "]";
  m += ",\"items\":[";
  for (std::size_t i = 0; i < item_count; ++i) {
    if (i != 0) {
      m += ",";
    }
    const BorrowedItemEntry entry = borrowed_items != nullptr
        ? (*borrowed_items)[i]
        : BorrowedItemEntry{&transaction.items[i].state, transaction.items[i].commands_null};
    const ItemState &item = *entry.state;
    m += "{\"id\":";
    append_json_int(m, item.id);
    m += ",\"origin\":";
    append_json_string(m, to_wire(item.origin));
    m += ",\"parent\":";
    if (item.parent.kind == ParentKind::None) {
      m += "null";
    } else {
      m += "{\"kind\":";
      append_json_string(m, to_wire(item.parent.kind));
      m += ",\"id\":";
      append_json_int(m, item.parent.id);
      m += "}";
    }
    m += ",\"children\":";
    append_json_id_array(m, item.children);
    m += ",\"visible\":";
    append_json_bool(m, item.visible);
    m += ",\"draw_index\":";
    append_json_int(m, item.draw_index);
    m += ",\"z_index\":";
    append_json_int(m, item.z_index);
    m += ",\"z_relative\":";
    append_json_bool(m, item.z_relative);
    m += ",\"behind\":";
    append_json_bool(m, item.behind);
    m += ",\"clip\":";
    append_json_bool(m, item.clip);
    m += ",\"custom_rect\":";
    append_json_bool(m, item.custom_rect);
    m += ",\"visibility_layer\":";
    append_json_int(m, item.visibility_layer);
    m += ",\"texture_filter\":";
    append_json_string(m, to_wire(item.texture_filter));
    m += ",\"texture_repeat\":";
    append_json_string(m, to_wire(item.texture_repeat));
    // render-stream.md "Canvases and items": material, use_parent_material, instance_params -- in that
    // order, before content_version. instance_params' floats continue the SAME param_f64 the
    // material table above already claimed (materials in
    // table order, then items in item order).
    m += ",\"material\":";
    if (item.has_material) {
      append_json_int(m, item.material);
    } else {
      m += "null";
    }
    m += ",\"use_parent_material\":";
    append_json_bool(m, item.use_parent_material);
    m += ",\"instance_params\":[";
    for (std::size_t p = 0; p < item.instance_params.size(); ++p) {
      if (p != 0) {
        m += ",";
      }
      append_param_entry(m, item.instance_params[p], param_f64);
    }
    m += "]";
    append_backbuffer_state(m, item, backbuffer_f32);
    if (item.use_identity_transform) {
      // Omit this optional key when false.
      m += ",\"use_identity_transform\":true";
    }
    if (item.skeleton) {
      m += ",\"skeleton\":";
      append_json_int(m, item.skeleton);
    }
    if (item.light_mask != 1) {
      m += ",\"light_mask\":";
      append_json_int(m, item.light_mask);
    }
    m += ",\"content_version\":";
    append_json_int(m, item.content_version);

    m += ",\"commands\":";
    if (entry.commands_null) {
      m += "null";
    } else {
      append_commands(m, item.commands.vector(), cmd_f32, cmd_i32);
    }
    m += "}";

    item_f32.insert(item_f32.end(), item.xform.begin(), item.xform.end());
    item_f32.insert(item_f32.end(), item.modulate.begin(), item.modulate.end());
    item_f32.insert(item_f32.end(), item.self_modulate.begin(), item.self_modulate.end());
    item_f32.insert(item_f32.end(), item.custom_rect_rect.begin(), item.custom_rect_rect.end());
  }
  m += "]";

  // render-stream.md "Canvas 2D": the globals' floats follow the instance parameters' and come
  // before the map shading of the textures below; their keys are after particle_emits.
  std::string globals_json;
  if (!transaction.globals.empty()) {
    globals_json += ",\"globals\":[";
    for (std::size_t i = 0; i < transaction.globals.size(); ++i) {
      if (i != 0) {
        globals_json += ",";
      }
      append_param_entry(globals_json, transaction.globals[i], param_f64);
    }
    globals_json += "]";
  }

  m += ",\"textures\":[";
  for (std::size_t i = 0; i < transaction.textures.size(); ++i) {
    if (i != 0) {
      m += ",";
    }
    append_texture_entry(m, transaction.textures[i], param_f64);
  }
  m += "]";

  std::vector<float> mesh_f32;
  mesh_f32.reserve(kMeshAabbFloats * transaction.meshes.size());
  // render-stream.md "Transaction blocks": the dynamic surface bodies, `u8` running over the
  // mesh entries in entry order.
  std::vector<std::uint8_t> mesh_u8;
  std::size_t mesh_bytes = 0;
  for (const auto &mesh : transaction.meshes) {
    if (mesh.dynamic && mesh.status == MeshStatus::Ok &&
        !std::binary_search(transaction.mesh_bodies_held.begin(), transaction.mesh_bodies_held.end(), mesh.id)) {
      for (const auto &surface : mesh.surfaces) {
        if (surface.body) mesh_bytes += surface.body->size();
      }
    }
  }
  mesh_u8.reserve(mesh_bytes);
  m += ",\"meshes\":[";
  for (std::size_t i = 0; i < transaction.meshes.size(); ++i) {
    if (i != 0) {
      m += ",";
    }
    const MeshEntry &mesh = transaction.meshes[i];
    const bool held = std::binary_search(transaction.mesh_bodies_held.begin(),
                                                transaction.mesh_bodies_held.end(), mesh.id);
    append_mesh_entry(m, mesh, mesh_f32, mesh_u8, held);
  }
  m += "]";

  // render-stream.md "Shaders and materials": shaders then materials, after meshes.
  m += ",\"shaders\":[";
  for (std::size_t i = 0; i < transaction.shaders.size(); ++i) {
    if (i != 0) {
      m += ",";
    }
    append_shader_entry(m, transaction.shaders[i]);
  }
  m += "]";
  m += materials_json;
  std::vector<float> mm_f32;
  append_multimesh_tables(m, transaction, mm_f32);
  std::vector<float> pt_f32;
  append_particle_tables(m, transaction, pt_f32);
  m += globals_json;
  if (!transaction.removed_globals.empty()) {
    m += ",\"removed_globals\":";
    append_json_string_array(m, transaction.removed_globals);
  }
  // render-stream.md "Canvas 2D": root_view is before shader_time, and its clear colour is after
  // every other param_f64 value except the time.
  if (transaction.root_view.has_value()) {
    const RootView &root = *transaction.root_view;
    m += ",\"root_view\":{\"canvas_cull_mask\":";
    append_json_int(m, root.canvas_cull_mask);
    m += ",\"snap_2d\":[";
    append_json_bool(m, root.snap_2d_transforms);
    m += ",";
    append_json_bool(m, root.snap_2d_vertices);
    m += "],\"f\":";
    append_json_int(m, static_cast<std::int64_t>(param_f64.size()));
    m += "}";
    param_f64.insert(param_f64.end(), root.clear_color.begin(), root.clear_color.end());
  }
  std::vector<float> skeleton_f32;
  if (!transaction.skeletons.empty()) {
    m += ",\"skeletons\":[";
    for (const SkeletonEntry &s : transaction.skeletons) {
      if (!skeleton_f32.empty()) m += ",";
      m += "{\"id\":";
      append_json_int(m, s.id);
      m += ",\"bones\":";
      append_json_int(m, s.floats.size() / 6 - 1);
      m += ",\"f\":";
      append_json_int(m, skeleton_f32.size());
      m += "}";
      skeleton_f32.insert(skeleton_f32.end(), s.floats.begin(), s.floats.end());
    }
    m += "]";
  }
  if (!transaction.removed_skeletons.empty()) {
    m += ",\"removed_skeletons\":";
    append_json_id_array(m, transaction.removed_skeletons);
  }
  std::vector<float> light_f32;
  if (!transaction.lights.empty()) {
    m += ",\"lights\":[";
    for (const PointLightEntry &light : transaction.lights) {
      if (!light_f32.empty()) m += ",";
      m += "{\"id\":";
      append_json_int(m, light.id);
      m += ",\"canvas\":";
      append_json_int(m, light.canvas);
      m += ",\"order\":";
      append_json_int(m, light.order);
      m += ",\"blend\":\"";
      m += light.blend == 1 ? "sub" : light.blend == 2 ? "mix" : "add";
      m += "\",\"item_mask\":";
      append_json_int(m, light.item_mask);
      m += ",\"z\":[";
      append_json_int(m, light.z[0]);
      m += ",";
      append_json_int(m, light.z[1]);
      m += "],\"layers\":[";
      append_json_int(m, light.layers[0]);
      m += ",";
      append_json_int(m, light.layers[1]);
      m += "],\"texture\":";
      append_json_int(m, light.texture);
      m += ",\"f\":";
      append_json_int(m, light_f32.size());
      m += "}";
      light_f32.insert(light_f32.end(), light.floats.begin(), light.floats.end());
    }
    m += "]";
  }
  if (!transaction.removed_lights.empty()) {
    m += ",\"removed_lights\":";
    append_json_id_array(m, transaction.removed_lights);
  }
  // P3-TM (render-stream.md "Transaction record"): the host's shader time, last in param_f64;
  // absent (no key) from a transaction whose state reads no TIME.
  if (transaction.shader_time.has_value()) {
    m += ",\"shader_time\":{\"f\":";
    append_json_int(m, static_cast<std::int64_t>(param_f64.size()));
    m += "}";
    param_f64.push_back(*transaction.shader_time);
  }
  // render-stream.md "Non-root viewports": removed_viewports and viewports after shader_time,
  // each only when non-empty; their floats in the trailing block viewport_f32.
  std::vector<float> viewport_f32;
  if (!transaction.removed_viewports.empty()) {
    m += ",\"removed_viewports\":";
    append_json_id_array(m, transaction.removed_viewports);
  }
  if (!transaction.viewports.empty()) {
    m += ",\"viewports\":[";
    for (std::size_t i = 0; i < transaction.viewports.size(); ++i) {
      if (i != 0) {
        m += ",";
      }
      append_viewport_entry(m, transaction.viewports[i], viewport_f32);
    }
    m += "]";
  }

  m += ",";
  std::array<BlockDescriptor, 14> descriptor{{
      {"item_f32", "f32", item_f32.size()},
      {"canvas_f32", "f32", canvas_f32.size()},
      {"cmd_f32", "f32", cmd_f32.size()},
      {"cmd_i32", "i32", cmd_i32.size()},
      {"mesh_f32", "f32", mesh_f32.size()},
      {"param_f64", "f64", param_f64.size()},
      {"backbuffer_f32", "f32", backbuffer_f32.size()},
      {"mesh_u8", "u8", mesh_u8.size()},
      {"mm_f32", "f32", mm_f32.size()},
  }};
  std::array<BlockPayload, 14> blocks{
      f32_payload(item_f32), f32_payload(canvas_f32), f32_payload(cmd_f32),
      i32_payload(cmd_i32), f32_payload(mesh_f32), f64_payload(param_f64),
      f32_payload(backbuffer_f32), u8_payload(mesh_u8), f32_payload(mm_f32),
  };
  // The multimesh block is required even when empty.
  std::size_t count = 9;
  if (!pt_f32.empty()) {
    descriptor[count] = {"pt_f32", "f32", pt_f32.size()};
    blocks[count++] = f32_payload(pt_f32);
  }
  if (!viewport_f32.empty()) {
    descriptor[count] = {"viewport_f32", "f32", viewport_f32.size()};
    blocks[count++] = f32_payload(viewport_f32);
  }
  if (!skeleton_f32.empty()) {
    descriptor[count] = {"skeleton_f32", "f32", skeleton_f32.size()};
    blocks[count++] = f32_payload(skeleton_f32);
  }
  if (!light_f32.empty()) {
    descriptor[count] = {"light_f32", "f32", light_f32.size()};
    blocks[count++] = f32_payload(light_f32);
  }
  if (world != nullptr) {
    descriptor[count] = {"rigid3d", "u8", world->bytes().size()};
    blocks[count++] = u8_payload(world->bytes());
  }
  append_blocks_descriptor(m, std::span(descriptor).first(count));
  m += "}";

  return assemble_record(m, std::span(blocks).first(count));
}

std::vector<std::uint8_t> encode_transaction(const Transaction &transaction,
                                             const rs::rigid3d::WorldBlock *world) {
  return encode_transaction_impl(transaction, nullptr, world);
}

std::vector<std::uint8_t> encode_transaction(const TransactionForEncoding &formed,
                                             const rs::rigid3d::WorldBlock *world) {
  return encode_transaction_impl(formed.transaction,
                                 formed.borrowed_items.empty() ? nullptr : &formed.borrowed_items,
                                 world);
}

std::vector<std::uint8_t> encode_end(const End &end) {
  std::string m;
  m += "{\"type\":\"end\",\"transactions\":";
  append_json_int(m, end.transactions);
  m += ",\"reason\":";
  append_json_string(m, to_wire(end.reason));
  m += ",\"stats\":{\"bytes_total\":";
  append_json_int(m, end.stats.bytes_total);
  m += ",\"encode_ns_total\":";
  append_json_int(m, end.stats.encode_ns_total);
  m += ",\"snapshot_ns_total\":";
  append_json_int(m, end.stats.snapshot_ns_total);
  m += ",\"diff_ns_total\":";
  append_json_int(m, end.stats.diff_ns_total);
  m += ",\"max_record_bytes\":";
  append_json_int(m, end.stats.max_record_bytes);
  m += ",\"full_transactions\":";
  append_json_int(m, end.stats.full_transactions);
  m += ",\"patch_transactions\":";
  append_json_int(m, end.stats.patch_transactions);
  m += ",\"resource_records\":";
  append_json_int(m, end.stats.resource_records);
  m += ",\"resource_bytes\":";
  append_json_int(m, end.stats.resource_bytes);
  m += "}";
  m += ",";
  append_blocks_descriptor(m, {});
  m += "}";

  return assemble_record(m, {});
}

std::vector<std::uint8_t> encode_resource_hint(const ResourceHint &hint) {
  std::string m;
  m += "{\"type\":\"resource_hint\",\"hash\":";
  append_json_string(m, hint.hash);
  m += ",\"kind\":\"texture\",\"format\":";
  append_json_string(m, hint.format);
  m += ",\"source_format\":";
  append_json_optional_string(m, hint.has_source_format, hint.source_format);
  m += ",\"width\":";
  append_json_int(m, hint.width);
  m += ",\"height\":";
  append_json_int(m, hint.height);
  m += ",\"mipmaps\":";
  append_json_bool(m, hint.mipmaps);
  m += ",\"payload_bytes\":";
  append_json_int(m, hint.payload_bytes);
  append_texture_variants(m, hint.variants);
  m += ",\"path\":";
  append_json_optional_string(m, hint.has_path, hint.path);
  m += ",\"cause\":";
  append_json_string(m, to_wire(hint.cause));
  m += ",\"priority\":";
  append_json_int(m, hint.priority);
  m += ",";
  append_blocks_descriptor(m, {});
  m += "}";
  return assemble_record(m, {});
}

std::vector<std::uint8_t> encode_resource_unhint(const std::string &hash) {
  std::string m;
  m += "{\"type\":\"resource_unhint\",\"hash\":";
  append_json_string(m, hash);
  m += ",";
  append_blocks_descriptor(m, {});
  m += "}";
  return assemble_record(m, {});
}

std::vector<std::uint8_t> encode_input_echo_ready(const std::string &stream_id, std::uint64_t run) {
  std::string m;
  m += "{\"type\":\"input_echo_ready\",\"stream_id\":";
  append_json_string(m, stream_id);
  m += ",\"run\":";
  append_json_int(m, run);
  m += ",";
  append_blocks_descriptor(m, {});
  m += "}";
  return assemble_record(m, {});
}

std::vector<std::uint8_t> encode_input_echo(const InputEchoRecord &record) {
  std::string m;
  m += "{\"type\":\"input_echo\",\"seq_txn\":";
  append_json_int(m, record.seq_txn);
  m += ",\"frame\":";
  append_json_int(m, record.frame);
  m += ",\"run\":";
  append_json_int(m, record.run);
  m += ",\"ids\":";
  append_json_id_array(m, record.ids);
  m += ",\"verified_ids\":";
  append_json_id_array(m, record.verified_ids);
  m += ",";
  append_blocks_descriptor(m, {});
  m += "}";
  return assemble_record(m, {});
}

std::vector<std::uint8_t> encode_resource(const ResourceRecord &record) {
  std::string m;
  m += "{\"type\":\"resource\",\"hash\":";
  append_json_string(m, record.hash);
  m += ",\"bytes\":";
  append_json_int(m, record.payload.size());
  m += ",";
  append_blocks_descriptor(m, {{"payload", "u8", record.payload.size()}});
  m += "}";

  const std::array blocks = {u8_payload(record.payload)};
  return assemble_record(m, blocks);
}

}  // namespace rs2
}  // namespace grc
