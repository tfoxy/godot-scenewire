#include "rs2_codec.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <tuple>
#include <utility>

namespace grc {
namespace rs2 {

namespace {

// ----------------------------------------------------------------- bytes
//
// Record framing is unchanged from render-stream-0.md ("Record framing") except for the new u8
// block type (render-stream-2.md "Record framing: the u8 block type"); these helpers extend
// rs1_codec.cpp's.

void append_u32le(std::string &out, std::uint32_t value) {
  out.push_back(static_cast<char>(value & 0xFF));
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>((value >> 16) & 0xFF));
  out.push_back(static_cast<char>((value >> 24) & 0xFF));
}

void append_f32le(std::string &out, float value) {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  append_u32le(out, bits);
}

// render-stream-4.md "Block type i32": little-endian two's-complement, same four-byte width as
// f32/u32; the sign is just how the bytes are later interpreted.
void append_i32le(std::string &out, std::int32_t value) {
  append_u32le(out, static_cast<std::uint32_t>(value));
}

void append_u64le(std::string &out, std::uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
  }
}

// render-stream-5.md "Block type f64": little-endian IEEE 754 binary64, 8 bytes per value.
void append_f64le(std::string &out, double value) {
  std::uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  append_u64le(out, bits);
}

std::vector<std::uint8_t> to_bytes(const std::string &s) {
  return std::vector<std::uint8_t>(s.begin(), s.end());
}

// One block's payload, tagged by type (render-stream-2.md "Record framing: the u8 block type";
// render-stream-4.md "Block type i32"; render-stream-5.md "Block type f64").
enum class BlockKind { F32, U8, I32, F64 };

struct BlockPayload {
  BlockKind kind = BlockKind::F32;
  std::vector<float> floats;          // F32
  std::vector<std::uint8_t> bytes;    // U8
  std::vector<std::int32_t> ints;     // I32
  std::vector<double> doubles;        // F64
};

BlockPayload f32_payload(std::vector<float> values) {
  BlockPayload p;
  p.kind = BlockKind::F32;
  p.floats = std::move(values);
  return p;
}

BlockPayload u8_payload(std::vector<std::uint8_t> values) {
  BlockPayload p;
  p.kind = BlockKind::U8;
  p.bytes = std::move(values);
  return p;
}

BlockPayload i32_payload(std::vector<std::int32_t> values) {
  BlockPayload p;
  p.kind = BlockKind::I32;
  p.ints = std::move(values);
  return p;
}

BlockPayload f64_payload(std::vector<double> values) {
  BlockPayload p;
  p.kind = BlockKind::F64;
  p.doubles = std::move(values);
  return p;
}

std::vector<std::uint8_t> assemble_record(const std::string &meta,
                                           const std::vector<BlockPayload> &blocks) {
  std::string body;
  append_u32le(body, static_cast<std::uint32_t>(meta.size()));
  body += meta;
  append_u32le(body, static_cast<std::uint32_t>(blocks.size()));
  for (const BlockPayload &block : blocks) {
    if (block.kind == BlockKind::U8) {
      append_u32le(body, static_cast<std::uint32_t>(block.bytes.size()));
      body.append(reinterpret_cast<const char *>(block.bytes.data()), block.bytes.size());
    } else if (block.kind == BlockKind::I32) {
      std::string payload;
      payload.reserve(block.ints.size() * 4);
      for (std::int32_t value : block.ints) {
        append_i32le(payload, value);
      }
      append_u32le(body, static_cast<std::uint32_t>(payload.size()));
      body += payload;
    } else if (block.kind == BlockKind::F64) {
      std::string payload;
      payload.reserve(block.doubles.size() * 8);
      for (double value : block.doubles) {
        append_f64le(payload, value);
      }
      append_u32le(body, static_cast<std::uint32_t>(payload.size()));
      body += payload;
    } else {
      std::string payload;
      payload.reserve(block.floats.size() * 4);
      for (float value : block.floats) {
        append_f32le(payload, value);
      }
      append_u32le(body, static_cast<std::uint32_t>(payload.size()));
      body += payload;
    }
  }
  std::string record;
  record.reserve(4 + body.size());
  append_u32le(record, static_cast<std::uint32_t>(body.size()));
  record += body;
  return to_bytes(record);
}

// ------------------------------------------------------------- canonical JSON

void append_json_string(std::string &out, const std::string &value) {
  out.push_back('"');
  for (unsigned char c : value) {
    if (c == '"') {
      out += "\\\"";
    } else if (c == '\\') {
      out += "\\\\";
    } else if (c >= 0x20 && c <= 0x7E) {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('?');
    }
  }
  out.push_back('"');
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
  out += std::to_string(value);
}

void append_json_bool(std::string &out, bool value) { out += value ? "true" : "false"; }

// render-stream-6.md "As built": the ONLY JSON-embedded float this wire carries
// (`viewport.font_oversampling`) -- every other float lives in a block (render-stream-0.md
// "Floats never appear in JSON"). Canonical form is the shortest fixed-point decimal (never
// scientific notation) that round-trips to the exact float64 widening of `value`, matching
// JavaScript's own `Number::toString` for this magnitude range (no trailing ".0" on a whole
// number) -- the TypeScript decoder's generic meta-noncanonical check re-serialises with
// `JSON.stringify`, so this encoder must already produce what that would. Python's
// `make_golden.py` implements the identical search (`_json_float()`).
void append_json_float(std::string &out, float value) {
  const double widened = static_cast<double>(value);
  char buf[64];
  for (int precision = 0; precision <= 17; ++precision) {
    std::snprintf(buf, sizeof(buf), "%.*f", precision, widened);
    if (std::strtod(buf, nullptr) == widened) {
      break;
    }
  }
  std::string s(buf);
  if (s.find('.') != std::string::npos) {
    std::size_t last_nonzero = s.find_last_not_of('0');
    if (s[last_nonzero] == '.') {
      --last_nonzero;
    }
    s.erase(last_nonzero + 1);
  }
  out += s;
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

void append_json_id_array(std::string &out, const std::vector<std::uint32_t> &values) {
  out.push_back('[');
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) {
      out.push_back(',');
    }
    append_json_int(out, values[i]);
  }
  out.push_back(']');
}

std::vector<std::string> sorted_copy(const std::vector<std::string> &values) {
  std::vector<std::string> copy = values;
  std::sort(copy.begin(), copy.end());
  return copy;
}

void append_blocks_descriptor(
    std::string &out, const std::vector<std::tuple<const char *, const char *, std::size_t>> &blocks) {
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

// render-stream-8.md "Resource tables": adopted_content is null for a created entry.
void append_json_adopted_content(std::string &out, AdoptedContent v) {
  switch (v) {
  case AdoptedContent::None: out += "null"; return;
  case AdoptedContent::Current: out += "\"current\""; return;
  case AdoptedContent::Creation: out += "\"creation\""; return;
  }
  out += "null";
}

void append_canvas_texture(std::string &out, const TextureEntry &t) {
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
  out += "}";
}

// render-stream-4.md "Mesh table": appends one mesh entry's JSON, pushing its custom AABB (when
// present) onto `mesh_f32` and recording the resulting offset as "f" -- the same running-offset
// pattern cmd_f32/"f" uses for commands, except here the stride is fixed (0 or 6 floats) rather
// than kind-dependent.
//
// render-stream-11.md "Mesh entry" (`mesh_u8` non-null exactly at /11): the key `u8` right after
// `f`. A dynamic `ok` mesh writes `hash: null` per surface and, unless `bodies_held`, appends its
// surface bodies (in surface order) to `mesh_u8`, recording the running offset as `u8`. Every
// other entry (static, unsupported, freed) writes `"u8":null`.
void append_mesh_entry(std::string &out, const MeshEntry &mesh, std::vector<float> &mesh_f32,
                       bool v8, std::vector<std::uint8_t> *mesh_u8 = nullptr,
                       bool bodies_held = false) {
  const bool dynamic = mesh_u8 != nullptr && mesh.dynamic && mesh.status == MeshStatus::Ok;
  out += "{\"id\":";
  append_json_int(out, mesh.id);
  if (v8) {
    // render-stream-8.md "Resource tables": origin may be "adopted"; adopted_content follows it.
    out += ",\"origin\":";
    append_json_string(out, to_wire(mesh.origin));
    out += ",\"adopted_content\":";
    append_json_adopted_content(out, mesh.adopted_content);
  } else {
    out += ",\"origin\":\"created\"";
  }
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
  if (mesh_u8 != nullptr) {
    out += ",\"u8\":";
    if (dynamic && !bodies_held) {
      append_json_int(out, mesh_u8->size());
      for (const MeshSurface &s : mesh.surfaces) {
        if (s.body != nullptr) {
          mesh_u8->insert(mesh_u8->end(), s.body->begin(), s.body->end());
        }
      }
    } else {
      out += "null";
    }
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
    // W11b: a dynamic surface's payload_bytes is its body's length; the snapshot keeps the GRM1
    // payload's for a /10 connection on the same host (rs_captured.h payload_refs).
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

void append_texture_variants(std::string &out, const std::vector<TextureVariant> &variants,
                             ProtocolVersion version) {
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
        (v.encoding == VariantEncoding::Block && version >= ProtocolVersion::V20) ||
        (v.encoding == VariantEncoding::Uastc && version >= ProtocolVersion::V23);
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

void append_texture_entry(std::string &out, const TextureEntry &t, bool v8, bool v9, bool v15,
                          bool v16, ProtocolVersion version) {
  out += "{\"id\":";
  append_json_int(out, t.id);
  if (v8) {
    out += ",\"origin\":";
    append_json_string(out, to_wire(t.origin));
    out += ",\"adopted_content\":";
    append_json_adopted_content(out, t.adopted_content);
  } else {
    out += ",\"origin\":\"created\"";
  }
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
  if (v8) {
    // render-stream-8.md "Resource tables": source_format, right after format.
    out += ",\"source_format\":";
    append_json_optional_string(out, t.has_source_format, t.source_format);
  }
  out += ",\"width\":";
  append_json_int(out, t.width);
  out += ",\"height\":";
  append_json_int(out, t.height);
  out += ",\"mipmaps\":";
  append_json_bool(out, t.mipmaps);
  out += ",\"payload_bytes\":";
  append_json_int(out, t.payload_bytes);
  if (v9) {
    // render-stream-9.md "Texture entries": variants, right after payload_bytes.
    append_texture_variants(out, t.variants, version);
  }
  if (v15 && t.size_override_w != 0) {
    // render-stream-15.md "Size override": optional, after variants and before canvas.
    out += ",\"size_override\":[";
    append_json_int(out, t.size_override_w);
    out += ",";
    append_json_int(out, t.size_override_h);
    out += "]";
  }
  if (v16 && t.kind == TextureKind::Viewport) {
    // render-stream-16.md "Texture kinds": the kind key, after variants and before canvas.
    out += ",\"viewport\":";
    append_json_int(out, t.viewport);
  } else if (v16 && t.kind == TextureKind::Proxy) {
    out += ",\"target\":";
    if (t.has_target) {
      append_json_int(out, t.target);
    } else {
      out += "null";
    }
  }
  append_canvas_texture(out, t);
  out += "}";
}

// render-stream-16.md "The viewport table": one viewport entry in spec key order. Its floats go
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

// render-stream-5.md "Material table": appends one <param> object, pushing its floats onto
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

// render-stream-5.md "Shader table".
void append_shader_entry(std::string &out, const ShaderEntry &s, bool v8) {
  out += "{\"id\":";
  append_json_int(out, s.id);
  if (v8) {
    out += ",\"origin\":";
    append_json_string(out, to_wire(s.origin));
  } else {
    out += ",\"origin\":\"created\"";
  }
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
    // PM5 (render-stream-12.md "The `particle_process_material` builtin"): only on a /12
    // transaction (lower_particles() replaces such an entry below /12).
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

// render-stream-5.md "Material table".
void append_material_entry(std::string &out, const MaterialEntry &m, std::vector<double> &param_f64,
                           bool v8) {
  out += "{\"id\":";
  append_json_int(out, m.id);
  if (v8) {
    out += ",\"origin\":";
    append_json_string(out, to_wire(m.origin));
  } else {
    out += ",\"origin\":\"created\"";
  }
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

// render-stream-10.md "Item": the two back-buffer keys, right after instance_params, each a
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
// indices to `cmd_i32`, the running offsets taken from those blocks' sizes (render-stream-1.md
// "Commands"; the same at every version). W11b: also what command_list_digest() hashes.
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
      // render-stream-3.md "Command": 14 floats (rect 4, src 4, modulate 4, px_range, scale).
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
      // render-stream-4.md "Command": 9 floats (from 2, to 2, colour 4, width 1).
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
      // render-stream-4.md "Command": width 1, points 2n, colours 4 x colors.size().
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
      // render-stream-4.md "Command": 7 floats (position 2, radius 1, colour 4).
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
      // render-stream-4.md "Command": points 2n, colours 4 x colors.size(), uvs 2 x uvs.size().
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
      // render-stream-4.md "Command": cmd_f32 as add_primitive; indices (int32) in cmd_i32.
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
      // render-stream-4.md "Command": rect 4, source 4, margin tl 2, margin br 2, modulate 4.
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
      // render-stream-4.md "Command": transform 6, modulate 4.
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
      // render-stream-4.md "Command": transform 6 (x.x, x.y, y.x, y.y, origin.x, origin.y).
      items_json += "{\"op\":\"add_set_transform\",\"f\":";
      append_json_int(items_json, cmd_f32.size());
      items_json += "}";
      cmd_f32.insert(cmd_f32.end(), command.transform.begin(), command.transform.end());
      break;
    case CommandKind::AddClipIgnore:
      // render-stream-4.md "Command": no floats, no "f" key.
      items_json += "{\"op\":\"add_clip_ignore\",\"ignore\":";
      append_json_bool(items_json, command.clip_ignore);
      items_json += "}";
      break;
    case CommandKind::AddMultimesh:
      // render-stream-11.md "As built (PM1)" rule 7: no floats, no "f" key.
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
      // render-stream-12.md "The command": no floats, no "f" key.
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

}  // namespace

void encode_command_list(const std::vector<Command> &commands, std::string *json,
                         std::vector<float> *cmd_f32, std::vector<std::int32_t> *cmd_i32) {
  append_commands(*json, commands, *cmd_f32, *cmd_i32);
}

std::vector<std::uint8_t> magic() {
  return std::vector<std::uint8_t>(kMagic.begin(), kMagic.end());
}

std::vector<std::uint8_t> magic(ProtocolVersion version) {
  if (version == ProtocolVersion::V23) {
    return std::vector<std::uint8_t>(kMagicV23.begin(), kMagicV23.end());
  }
  if (version == ProtocolVersion::V22) {
    return std::vector<std::uint8_t>(kMagicV22.begin(), kMagicV22.end());
  }
  if (version == ProtocolVersion::V21) {
    return std::vector<std::uint8_t>(kMagicV21.begin(), kMagicV21.end());
  }
  if (version == ProtocolVersion::V20) {
    return std::vector<std::uint8_t>(kMagicV20.begin(), kMagicV20.end());
  }
  if (version == ProtocolVersion::V19) {
    return std::vector<std::uint8_t>(kMagicV19.begin(), kMagicV19.end());
  }
  if (version == ProtocolVersion::V18) {
    return std::vector<std::uint8_t>(kMagicV18.begin(), kMagicV18.end());
  }
  if (is_v17_or_later(version)) {
    return std::vector<std::uint8_t>(kMagicV17.begin(), kMagicV17.end());
  }
  if (version == ProtocolVersion::V16) {
    return std::vector<std::uint8_t>(kMagicV16.begin(), kMagicV16.end());
  }
  if (version == ProtocolVersion::V15) {
    return std::vector<std::uint8_t>(kMagicV15.begin(), kMagicV15.end());
  }
  if (version == ProtocolVersion::V14) {
    return std::vector<std::uint8_t>(kMagicV14.begin(), kMagicV14.end());
  }
  if (version == ProtocolVersion::V13) {
    return std::vector<std::uint8_t>(kMagicV13.begin(), kMagicV13.end());
  }
  if (version == ProtocolVersion::V12) {
    return std::vector<std::uint8_t>(kMagicV12.begin(), kMagicV12.end());
  }
  if (version == ProtocolVersion::V11) {
    return std::vector<std::uint8_t>(kMagicV11.begin(), kMagicV11.end());
  }
  if (version == ProtocolVersion::V10) {
    return std::vector<std::uint8_t>(kMagicV10.begin(), kMagicV10.end());
  }
  if (version == ProtocolVersion::V9) {
    return std::vector<std::uint8_t>(kMagicV9.begin(), kMagicV9.end());
  }
  if (version == ProtocolVersion::V8) {
    return std::vector<std::uint8_t>(kMagicV8.begin(), kMagicV8.end());
  }
  if (version == ProtocolVersion::V7) {
    return std::vector<std::uint8_t>(kMagicV7.begin(), kMagicV7.end());
  }
  if (version == ProtocolVersion::V6) {
    return std::vector<std::uint8_t>(kMagicV6.begin(), kMagicV6.end());
  }
  if (version == ProtocolVersion::V5) {
    return std::vector<std::uint8_t>(kMagicV5.begin(), kMagicV5.end());
  }
  if (version == ProtocolVersion::V4) {
    return std::vector<std::uint8_t>(kMagicV4.begin(), kMagicV4.end());
  }
  return version == ProtocolVersion::V3
             ? std::vector<std::uint8_t>(kMagicV3.begin(), kMagicV3.end())
             : std::vector<std::uint8_t>(kMagic.begin(), kMagic.end());
}

std::vector<std::uint8_t> encode_session(const Session &session) {
  std::string m;
  m += "{\"type\":\"session\",\"protocol\":";
  const char *protocol =
      session.version == ProtocolVersion::V23 ? kProtocolV23 :
      session.version == ProtocolVersion::V22 ? kProtocolV22 :
      session.version == ProtocolVersion::V21 ? kProtocolV21 :
      session.version == ProtocolVersion::V20 ? kProtocolV20 :
      session.version == ProtocolVersion::V19 ? kProtocolV19 :
      session.version == ProtocolVersion::V18
          ? kProtocolV18
          : is_v17_or_later(session.version) ? kProtocolV17
          : session.version == ProtocolVersion::V16
          ? kProtocolV16
          : session.version == ProtocolVersion::V15
          ? kProtocolV15
          : session.version == ProtocolVersion::V14
          ? kProtocolV14
          : session.version == ProtocolVersion::V13
          ? kProtocolV13
          : session.version == ProtocolVersion::V12
          ? kProtocolV12
          : session.version == ProtocolVersion::V11
          ? kProtocolV11
          : session.version == ProtocolVersion::V10
          ? kProtocolV10
          : session.version == ProtocolVersion::V9
          ? kProtocolV9
          : session.version == ProtocolVersion::V8
          ? kProtocolV8
          : session.version == ProtocolVersion::V7
          ? kProtocolV7
          : (session.version == ProtocolVersion::V6
                 ? kProtocolV6
                 : (session.version == ProtocolVersion::V5
                        ? kProtocolV5
                        : (session.version == ProtocolVersion::V4
                               ? kProtocolV4
                               : (session.version == ProtocolVersion::V3 ? kProtocolV3
                                                                          : kProtocol))));
  append_json_string(m, protocol);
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

  // is_v9 means "V9 or later": /10 is /9 plus render-stream-10.md's list, none of it in the
  // session but the protocol string and the features (which the caller computes).
  const bool is_v9 = is_v9_or_later(session.version);
  // is_v8 means "V8 or later": /9 is /8 plus render-stream-9.md's list.
  const bool is_v8 = is_v9 || session.version == ProtocolVersion::V8;
  // is_v7 means "V7 or later": /8 is /7 plus render-stream-8.md's list, so it keeps the
  // publication credit_window.
  const bool is_v7 = is_v8 || session.version == ProtocolVersion::V7;
  // is_v6 means "V6 or later": /7 is a delta on /6 that keeps everything /6 added (presentation
  // stretch declarations, the top-level publication key, canvas layer/sublayer) unless
  // render-stream-7.md says otherwise.
  const bool is_v6 = is_v7 || session.version == ProtocolVersion::V6;
  // is_v5 means "V5 or later": /6 is a delta on /5 that keeps everything /5 added (shader/
  // material tables, canvas modulate, item material state) unless render-stream-6.md says
  // otherwise.
  const bool is_v5 = is_v6 || session.version == ProtocolVersion::V5;
  const bool is_v4_or_later = is_v5 || session.version == ProtocolVersion::V4;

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
  if (is_v6) {
    // render-stream-6.md "Session": presentation_size, right after root_size_policy and before
    // host_size_status.
    m += ",\"presentation_size\":[";
    append_json_int(m, session.viewport.presentation_size[0]);
    m += ",";
    append_json_int(m, session.viewport.presentation_size[1]);
    m += "]";
  }
  m += ",\"host_size_status\":";
  append_json_string(m, to_wire(session.viewport.host_size_status));
  m += ",\"host_window_size\":[";
  append_json_int(m, session.viewport.host_window_size[0]);
  m += ",";
  append_json_int(m, session.viewport.host_window_size[1]);
  m += "]";
  if (is_v6) {
    // render-stream-6.md "Session": font_oversampling and snap_2d, after host_window_size.
    m += ",\"font_oversampling\":";
    append_json_float(m, session.viewport.font_oversampling);
    m += ",\"snap_2d\":{\"transforms\":";
    append_json_bool(m, session.viewport.snap_2d.transforms);
    m += ",\"vertices\":";
    append_json_bool(m, session.viewport.snap_2d.vertices);
    m += "}";
  }
  m += "}";

  m += ",\"resources\":{\"hash\":\"sha256\",";
  if (is_v5) {
    // render-stream-5.md "Session": "payloads" gains "render-stream-shader/1", sorted ascending:
    // render-stream-mesh/1, render-stream-shader/1, render-stream-texture/1.
    m += "\"payloads\":";
    append_json_string_array(m, {kMeshPayloadSchema, kShaderPayloadSchema, kPayloadSchema});
  } else if (is_v4_or_later) {
    // render-stream-4.md "Resources": "payload" (one schema string) becomes "payloads" (a sorted
    // array): the mesh and texture payload formats share one resource policy.
    m += "\"payloads\":";
    append_json_string_array(m, {kMeshPayloadSchema, kPayloadSchema});
  } else {
    m += "\"payload\":";
    append_json_string(m, kPayloadSchema);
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
  if (is_v8) {
    // render-stream-8.md "Session": decode, after auth (the end of the resources object).
    m += ",\"decode\":";
    append_json_string(m, to_wire(session.resources.decode));
  }
  if (is_v9) {
    // render-stream-9.md "Session": texture_delivery, right after decode (the end of resources).
    // (The design text called it resources.delivery, a key /2 already uses for out-of-band.)
    m += ",\"texture_delivery\":{\"mode\":";
    append_json_string(m, session.resources.texture_delivery.mode);
    m += ",\"encoder\":";
    append_json_optional_string(m, session.resources.texture_delivery.has_encoder,
                                session.resources.texture_delivery.encoder);
    m += "}";
  }
  if (is_v11_or_later(session.version)) {
    // render-stream-11.md "Session record": mesh_dynamic, last, right after texture_delivery.
    m += ",\"mesh_dynamic\":{\"mode\":";
    append_json_string(m, to_wire(session.resources.mesh_dynamic.mode));
    m += ",\"frames\":";
    append_json_int(m, session.resources.mesh_dynamic.frames);
    m += ",\"max_bytes\":";
    append_json_int(m, session.resources.mesh_dynamic.max_bytes);
    m += "}";
  }
  m += "}";

  if (is_v5) {
    // render-stream-5.md "Session": a new "materials" key, right after "resources".
    m += ",\"materials\":{\"shader_policy\":";
    append_json_string(m, to_wire(session.materials.shader_policy));
    m += "}";
  }

  m += ",\"features\":{\"ops\":";
  append_json_string_array(m, session.features.ops);
  m += ",\"item_state\":";
  append_json_string_array(m, session.features.item_state);
  if (is_v5) {
    // render-stream-5.md "Session": a new "canvas_state" key, right after "item_state".
    m += ",\"canvas_state\":";
    append_json_string_array(m, session.features.canvas_state);
  }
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

  if (is_v6) {
    // render-stream-6.md "Session": a new top-level "publication" key, right after "features"
    // -- distinct from features.publication above.
    m += ",\"publication\":{\"mode\":";
    append_json_string(m, to_wire(session.publication.mode));
    m += ",\"target_fps\":";
    if (session.publication.has_target_fps) {
      append_json_int(m, session.publication.target_fps);
    } else {
      m += "null";
    }
    if (is_v7) {
      // render-stream-7.md "Session": publication gains credit_window, right after target_fps.
      m += ",\"credit_window\":";
      append_json_int(m, session.publication.credit_window);
    }
    m += "}";
  }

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
  // Present only in a skip session, only at /4 and /5;
  // a strict session encodes exactly as before the policy existed.
  if (session.unknown_item_policy == UnknownItemPolicy::Skip && is_v4_or_later) {
    m += ",\"unknown_item_policy\":\"skip\"";
  }
  if (is_v8) {
    // render-stream-8.md "Session": adoption, always present at /8, right after
    // unknown_item_policy (or after sabotage when that key is absent).
    m += ",\"adoption\":";
    if (session.adoption.present) {
      m += "{\"mode\":\"arm\",\"frame\":";
      append_json_int(m, session.adoption.frame);
      m += "}";
    } else {
      m += "null";
    }
  }
  if (is_v16(session.version)) {
    // render-stream-16.md "Session: viewports": always present at /16, the last key before blocks.
    m += ",\"viewports\":";
    append_json_string(m, to_wire(session.viewports));
  }
  if (is_v17_or_later(session.version) && session.client_tweens) {
    m += ",\"client_tweens\":true";
  }
  if (session.version >= ProtocolVersion::V21 && session.loading_previews) {
    m += ",\"loading_previews\":" + session.loading_previews->json;
  }
  if (session.version >= ProtocolVersion::V22 && session.client_flipbooks) {
    m += ",\"client_flipbooks\":true";
  }
  m += ",";
  append_blocks_descriptor(m, {{"clear_color", "f32", 4},
                                {"root_canvas_xform", "f32", 6},
                                {"host_visible_rect", "f32", 4},
                                {"host_final_xform", "f32", 6},
                                {"content_scale_factor", "f32", 1}});
  m += "}";

  const std::vector<BlockPayload> blocks = {
      f32_payload(std::vector<float>(session.clear_color.begin(), session.clear_color.end())),
      f32_payload(std::vector<float>(session.root_canvas_xform.begin(), session.root_canvas_xform.end())),
      f32_payload(std::vector<float>(session.host_visible_rect.begin(), session.host_visible_rect.end())),
      f32_payload(std::vector<float>(session.host_final_xform.begin(), session.host_final_xform.end())),
      f32_payload(std::vector<float>{session.content_scale_factor}),
  };
  return assemble_record(m, blocks);
}

std::vector<std::uint8_t> encode_transaction(const Transaction &transaction) {
  // render-stream-7.md: transactions are byte-identical to /6, so is_v6
  // (meaning "V6 or later") is only needed for the unknown_items version gate below and the
  // canvas layer/sublayer keys /6 added.
  // render-stream-10.md: /10 is /9 plus the two back-buffer item keys and the backbuffer_f32 block.
  // v10 means "V10 or later"; render-stream-11.md: /11 is /10 plus the mesh `u8` key, null dynamic
  // surface hashes, a patched `unsupported` and the blocks mesh_u8 and mm_f32.
  const bool v12 = is_v12_or_later(transaction.version);
  const bool v11 = is_v11_or_later(transaction.version);
  const bool v10 = v11 || transaction.version == ProtocolVersion::V10;
  const bool v9 = v10 || transaction.version == ProtocolVersion::V9;
  const bool v8 = v9 || transaction.version == ProtocolVersion::V8;
  const bool is_v6 = transaction.version == ProtocolVersion::V6 ||
                      transaction.version == ProtocolVersion::V7 || v8;
  std::string m;
  m += "{\"type\":\"transaction\",\"seq\":";
  append_json_int(m, transaction.seq);
  m += ",\"frame\":";
  append_json_int(m, transaction.frame);
  if (is_v17_or_later(transaction.version) && transaction.t_us) {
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

  // render-stream-11.md "Patched `unsupported`": null in a /11 patch whose list equals the base's.
  const bool unsupported_null =
      v11 && transaction.encoding == Encoding::Patch && transaction.unsupported_as_base;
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

  // In a session that declares
  // `unknown_item_policy: "skip"` (and only then, at /4, /5 and /6), every transaction carries
  // what it left out, right after `unsupported`. Complete in full and patch transactions alike.
  if (transaction.unknown_items.present && (transaction.version == ProtocolVersion::V4 ||
                                            transaction.version == ProtocolVersion::V5 ||
                                            is_v6)) {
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

  // is_v5 means "V5 or later" (see rs2_diff.cpp's make_patch() comment).
  const bool is_v5 = is_v6 || transaction.version == ProtocolVersion::V5;
  const bool is_v4 = is_v5 || transaction.version == ProtocolVersion::V4;

  m += ",\"removed_canvases\":";
  append_json_id_array(m, transaction.removed_canvases);
  m += ",\"removed_items\":";
  append_json_id_array(m, transaction.removed_items);
  m += ",\"removed_textures\":";
  append_json_id_array(m, transaction.removed_textures);
  if (is_v4) {
    m += ",\"removed_meshes\":";
    append_json_id_array(m, transaction.removed_meshes);
  }
  if (is_v5) {
    // render-stream-5.md "Shader table"/"Material table": removed_shaders/removed_materials
    // follow removed_meshes, mirroring the mesh table's own position after removed_textures.
    m += ",\"removed_shaders\":";
    append_json_id_array(m, transaction.removed_shaders);
    m += ",\"removed_materials\":";
    append_json_id_array(m, transaction.removed_materials);
  }

  std::vector<float> canvas_f32;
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
    if (is_v6) {
      // render-stream-6.md "Canvas": layer/sublayer, right after attached and before items.
      m += ",\"layer\":";
      append_json_int(m, canvas.layer);
      m += ",\"sublayer\":";
      append_json_int(m, canvas.sublayer);
    }
    m += ",\"items\":";
    append_json_id_array(m, canvas.items);
    m += "}";
    canvas_f32.insert(canvas_f32.end(), canvas.xform.begin(), canvas.xform.end());
    if (is_v5) {
      // render-stream-5.md "Canvas": canvas_f32 grows from 6 to 10 floats per canvas (xform 6,
      // modulate 4).
      canvas_f32.insert(canvas_f32.end(), canvas.modulate.begin(), canvas.modulate.end());
    }
  }
  m += "]";

  std::vector<float> item_f32;
  std::vector<float> cmd_f32;
  std::vector<std::int32_t> cmd_i32;  // new at /4: add_triangle_array's indices
  // render-stream-5.md "Material table" (D8 "param-offset"): "f" is a running offset into
  // param_f64 over MATERIALS IN TABLE ORDER FIRST, then items in item order -- so `materials_json`
  // is built (and claims its floats) before the items loop below, even though "materials" is the
  // LAST key in the transaction's JSON (after "shaders"). `m` only gains the pieces built so far
  // (through "canvases"); every later piece is assembled into its own buffer and spliced into `m`
  // in true JSON key order once all of them (and their floats) are known.
  std::vector<double> param_f64;
  // render-stream-10.md "Transaction blocks": `f` runs over the items in entry order, within an
  // item canvas_group (2 floats) before copy_to_backbuffer (4 floats).
  std::vector<float> backbuffer_f32;
  std::string materials_json;
  if (is_v5) {
    materials_json += ",\"materials\":[";
    for (std::size_t i = 0; i < transaction.materials.size(); ++i) {
      if (i != 0) {
        materials_json += ",";
      }
      append_material_entry(materials_json, transaction.materials[i], param_f64, v8);
    }
    materials_json += "]";
  }
  std::string items_json;
  items_json += ",\"items\":[";
  for (std::size_t i = 0; i < transaction.items.size(); ++i) {
    if (i != 0) {
      items_json += ",";
    }
    const ItemEntry &entry = transaction.items[i];
    const ItemState &item = entry.state;
    items_json += "{\"id\":";
    append_json_int(items_json, item.id);
    items_json += ",\"origin\":";
    append_json_string(items_json, to_wire(item.origin));
    items_json += ",\"parent\":";
    if (item.parent.kind == ParentKind::None) {
      items_json += "null";
    } else {
      items_json += "{\"kind\":";
      append_json_string(items_json, to_wire(item.parent.kind));
      items_json += ",\"id\":";
      append_json_int(items_json, item.parent.id);
      items_json += "}";
    }
    items_json += ",\"children\":";
    append_json_id_array(items_json, item.children);
    items_json += ",\"visible\":";
    append_json_bool(items_json, item.visible);
    items_json += ",\"draw_index\":";
    append_json_int(items_json, item.draw_index);
    items_json += ",\"z_index\":";
    append_json_int(items_json, item.z_index);
    items_json += ",\"z_relative\":";
    append_json_bool(items_json, item.z_relative);
    items_json += ",\"behind\":";
    append_json_bool(items_json, item.behind);
    items_json += ",\"clip\":";
    append_json_bool(items_json, item.clip);
    items_json += ",\"custom_rect\":";
    append_json_bool(items_json, item.custom_rect);
    items_json += ",\"visibility_layer\":";
    append_json_int(items_json, item.visibility_layer);
    items_json += ",\"texture_filter\":";
    append_json_string(items_json, to_wire(item.texture_filter));
    items_json += ",\"texture_repeat\":";
    append_json_string(items_json, to_wire(item.texture_repeat));
    if (is_v5) {
      // render-stream-5.md "Item": material, use_parent_material, instance_params -- in that
      // order, before content_version. instance_params' floats continue the SAME param_f64 the
      // material table above already claimed (materials in
      // table order, then items in item order).
      items_json += ",\"material\":";
      if (item.has_material) {
        append_json_int(items_json, item.material);
      } else {
        items_json += "null";
      }
      items_json += ",\"use_parent_material\":";
      append_json_bool(items_json, item.use_parent_material);
      items_json += ",\"instance_params\":[";
      for (std::size_t p = 0; p < item.instance_params.size(); ++p) {
        if (p != 0) {
          items_json += ",";
        }
        append_param_entry(items_json, item.instance_params[p], param_f64);
      }
      items_json += "]";
    }
    if (v10) {
      append_backbuffer_state(items_json, item, backbuffer_f32);
    }
    if (v11 && item.use_identity_transform) {
      // UIT (render-stream-11.md "As built (UIT)"): an optional key, present only when true, so
      // a /11 stream whose host never makes the call is byte-identical to before UIT.
      items_json += ",\"use_identity_transform\":true";
    }
    items_json += ",\"content_version\":";
    append_json_int(items_json, item.content_version);

    items_json += ",\"commands\":";
    if (entry.commands_null) {
      items_json += "null";
    } else {
      append_commands(items_json, item.commands.vector(), cmd_f32, cmd_i32);
    }
    items_json += "}";

    item_f32.insert(item_f32.end(), item.xform.begin(), item.xform.end());
    item_f32.insert(item_f32.end(), item.modulate.begin(), item.modulate.end());
    item_f32.insert(item_f32.end(), item.self_modulate.begin(), item.self_modulate.end());
    item_f32.insert(item_f32.end(), item.custom_rect_rect.begin(), item.custom_rect_rect.end());
  }
  items_json += "]";
  m += items_json;

  m += ",\"textures\":[";
  for (std::size_t i = 0; i < transaction.textures.size(); ++i) {
    if (i != 0) {
      m += ",";
    }
    append_texture_entry(m, transaction.textures[i], v8, v9,
                         is_v15_or_later(transaction.version),
                         is_v16(transaction.version), transaction.version);
  }
  m += "]";

  std::vector<float> mesh_f32;
  // render-stream-11.md "Transaction blocks": the dynamic surface bodies, `u8` running over the
  // mesh entries in entry order.
  std::vector<std::uint8_t> mesh_u8;
  if (is_v4) {
    m += ",\"meshes\":[";
    for (std::size_t i = 0; i < transaction.meshes.size(); ++i) {
      if (i != 0) {
        m += ",";
      }
      const MeshEntry &mesh = transaction.meshes[i];
      const bool held = v11 && std::binary_search(transaction.mesh_bodies_held.begin(),
                                                  transaction.mesh_bodies_held.end(), mesh.id);
      append_mesh_entry(m, mesh, mesh_f32, v8, v11 ? &mesh_u8 : nullptr, held);
    }
    m += "]";
  }

  if (is_v5) {
    // render-stream-5.md "Shader table"/"Material table": shaders then materials, after meshes.
    m += ",\"shaders\":[";
    for (std::size_t i = 0; i < transaction.shaders.size(); ++i) {
      if (i != 0) {
        m += ",";
      }
      append_shader_entry(m, transaction.shaders[i], v8);
    }
    m += "]";
    m += materials_json;
  }
  // PM1 (render-stream-11.md "As built (PM1)" rules 1, 2 and 4): the multimesh table right after
  // the materials, then removed_multimeshes, each only when non-empty. mm_f32 runs over the
  // entries in entry order: the six custom-AABB floats at `aabb_f` (not for a freed entry), then,
  // when the buffer travels, its instances x stride floats at `buffer_f`.
  std::vector<float> mm_f32;
  if (v11 && !transaction.multimeshes.empty()) {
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
  if (v11 && !transaction.removed_multimeshes.empty()) {
    m += ",\"removed_multimeshes\":";
    append_json_id_array(m, transaction.removed_multimeshes);
  }
  // PM5 (render-stream-12.md "Particles table", "The emit list"): particles, removed_particles
  // and particle_emits right after removed_multimeshes, each only when non-empty; their floats in
  // the optional tenth block pt_f32 (entries in entry order, then the emits in list order).
  std::vector<float> pt_f32;
  if (v12 && !transaction.particles.empty()) {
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
  if (v12 && !transaction.removed_particles.empty()) {
    m += ",\"removed_particles\":";
    append_json_id_array(m, transaction.removed_particles);
  }
  if (v12 && !transaction.particle_emits.empty()) {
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
  // P3-TM (render-stream-10.md "Shader time"): the host's shader time, last in param_f64, right
  // after the materials; absent (no key) from a transaction whose state reads no TIME.
  if (v10 && transaction.shader_time.has_value()) {
    m += ",\"shader_time\":{\"f\":";
    append_json_int(m, static_cast<std::int64_t>(param_f64.size()));
    m += "}";
    param_f64.push_back(*transaction.shader_time);
  }
  // render-stream-16.md "The viewport table": removed_viewports and viewports after shader_time,
  // each only when non-empty; their floats in the trailing block viewport_f32.
  std::vector<float> viewport_f32;
  if (is_v16(transaction.version) && !transaction.removed_viewports.empty()) {
    m += ",\"removed_viewports\":";
    append_json_id_array(m, transaction.removed_viewports);
  }
  if (is_v16(transaction.version) && !transaction.viewports.empty()) {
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
  if (!viewport_f32.empty()) {
    // render-stream-16.md: viewport_f32 after every other block (after pt_f32 when present),
    // exactly when `viewports` is non-empty (is_v16 gates viewport_f32 itself).
    std::vector<std::tuple<const char *, const char *, std::size_t>> descriptor = {
        {"item_f32", "f32", item_f32.size()},
        {"canvas_f32", "f32", canvas_f32.size()},
        {"cmd_f32", "f32", cmd_f32.size()},
        {"cmd_i32", "i32", cmd_i32.size()},
        {"mesh_f32", "f32", mesh_f32.size()},
        {"param_f64", "f64", param_f64.size()},
        {"backbuffer_f32", "f32", backbuffer_f32.size()},
        {"mesh_u8", "u8", mesh_u8.size()},
        {"mm_f32", "f32", mm_f32.size()}};
    if (!pt_f32.empty()) {
      descriptor.emplace_back("pt_f32", "f32", pt_f32.size());
    }
    descriptor.emplace_back("viewport_f32", "f32", viewport_f32.size());
    append_blocks_descriptor(m, descriptor);
  } else if (v12 && !pt_f32.empty()) {
    // PM5: the tenth block pt_f32, present only when it holds a float.
    append_blocks_descriptor(m, {{"item_f32", "f32", item_f32.size()},
                                  {"canvas_f32", "f32", canvas_f32.size()},
                                  {"cmd_f32", "f32", cmd_f32.size()},
                                  {"cmd_i32", "i32", cmd_i32.size()},
                                  {"mesh_f32", "f32", mesh_f32.size()},
                                  {"param_f64", "f64", param_f64.size()},
                                  {"backbuffer_f32", "f32", backbuffer_f32.size()},
                                  {"mesh_u8", "u8", mesh_u8.size()},
                                  {"mm_f32", "f32", mm_f32.size()},
                                  {"pt_f32", "f32", pt_f32.size()}});
  } else if (v11) {
    // The ninth block mm_f32: the multimesh floats (PM1 rule 4).
    append_blocks_descriptor(m, {{"item_f32", "f32", item_f32.size()},
                                  {"canvas_f32", "f32", canvas_f32.size()},
                                  {"cmd_f32", "f32", cmd_f32.size()},
                                  {"cmd_i32", "i32", cmd_i32.size()},
                                  {"mesh_f32", "f32", mesh_f32.size()},
                                  {"param_f64", "f64", param_f64.size()},
                                  {"backbuffer_f32", "f32", backbuffer_f32.size()},
                                  {"mesh_u8", "u8", mesh_u8.size()},
                                  {"mm_f32", "f32", mm_f32.size()}});
  } else if (v10) {
    append_blocks_descriptor(m, {{"item_f32", "f32", item_f32.size()},
                                  {"canvas_f32", "f32", canvas_f32.size()},
                                  {"cmd_f32", "f32", cmd_f32.size()},
                                  {"cmd_i32", "i32", cmd_i32.size()},
                                  {"mesh_f32", "f32", mesh_f32.size()},
                                  {"param_f64", "f64", param_f64.size()},
                                  {"backbuffer_f32", "f32", backbuffer_f32.size()}});
  } else if (is_v5) {
    append_blocks_descriptor(m, {{"item_f32", "f32", item_f32.size()},
                                  {"canvas_f32", "f32", canvas_f32.size()},
                                  {"cmd_f32", "f32", cmd_f32.size()},
                                  {"cmd_i32", "i32", cmd_i32.size()},
                                  {"mesh_f32", "f32", mesh_f32.size()},
                                  {"param_f64", "f64", param_f64.size()}});
  } else if (is_v4) {
    append_blocks_descriptor(m, {{"item_f32", "f32", item_f32.size()},
                                  {"canvas_f32", "f32", canvas_f32.size()},
                                  {"cmd_f32", "f32", cmd_f32.size()},
                                  {"cmd_i32", "i32", cmd_i32.size()},
                                  {"mesh_f32", "f32", mesh_f32.size()}});
  } else {
    append_blocks_descriptor(m, {{"item_f32", "f32", item_f32.size()},
                                  {"canvas_f32", "f32", canvas_f32.size()},
                                  {"cmd_f32", "f32", cmd_f32.size()}});
  }
  m += "}";

  std::vector<BlockPayload> blocks = {f32_payload(item_f32), f32_payload(canvas_f32),
                                       f32_payload(cmd_f32)};
  if (is_v4) {
    blocks.push_back(i32_payload(cmd_i32));
    blocks.push_back(f32_payload(mesh_f32));
  }
  if (is_v5) {
    blocks.push_back(f64_payload(param_f64));
  }
  if (v10) {
    blocks.push_back(f32_payload(backbuffer_f32));
  }
  if (v11) {
    blocks.push_back(u8_payload(std::move(mesh_u8)));
    blocks.push_back(f32_payload(std::move(mm_f32)));
  }
  if (v12 && !pt_f32.empty()) {
    blocks.push_back(f32_payload(std::move(pt_f32)));
  }
  if (!viewport_f32.empty()) {
    blocks.push_back(f32_payload(std::move(viewport_f32)));
  }
  return assemble_record(m, blocks);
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
  append_texture_variants(m, hint.variants, hint.wire_version);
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

std::vector<std::uint8_t> encode_resource(const ResourceRecord &record) {
  std::string m;
  m += "{\"type\":\"resource\",\"hash\":";
  append_json_string(m, record.hash);
  m += ",\"bytes\":";
  append_json_int(m, record.payload.size());
  m += ",";
  append_blocks_descriptor(m, {{"payload", "u8", record.payload.size()}});
  m += "}";

  const std::vector<BlockPayload> blocks = {u8_payload(record.payload)};
  return assemble_record(m, blocks);
}

}  // namespace rs2
}  // namespace grc
