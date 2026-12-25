#include "rs_mesh_payload.h"

namespace grc {
namespace rs {

namespace {

constexpr const char *kPrimitiveNames[kMeshPrimitiveCount] = {
    "points", "lines", "line_strip", "triangles", "triangle_strip",
};

// What a conversion leaves out besides z.
constexpr std::uint64_t kDropped = kArrayFormatNormal | kArrayFormatTangent | kArrayFormatTexUv2 |
                                   kArrayFormatCustom2 | kArrayFormatCustom3;

void put_u32le(std::vector<std::uint8_t> *out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    out->push_back(static_cast<std::uint8_t>(value >> (8 * i)));
  }
}

void put_f32le(std::vector<std::uint8_t> *out, float value) {
  std::uint32_t bits = 0;
  __builtin_memcpy(&bits, &value, sizeof(bits));
  put_u32le(out, bits);
}

}  // namespace

const char *mesh_primitive_name(std::int32_t primitive) {
  if (primitive < 0 || primitive >= kMeshPrimitiveCount) {
    return nullptr;
  }
  return kPrimitiveNames[primitive];
}

SurfaceClassification classify_surface(const SurfaceFacts &facts) {
  SurfaceClassification result;
  // D16: blend-shape data is its own typed refusal, checked first (a surface can carry both a
  // disallowed format bit and blend-shape data; the contract names blend-shapes independently).
  if (facts.blend_shape_data_bytes > 0) {
    result.reason = "mesh-blend-shapes";
    return result;
  }
  if (mesh_primitive_name(facts.primitive) == nullptr) {
    result.reason = "mesh-format";
    return result;
  }
  if ((facts.format & (kArrayFlagCompressAttributes | kArrayFormatCustom0 |
                       kArrayFormatCustom1)) != 0) {
    // Compressed attributes are never float32/RGBA8-unorm as D7 requires; a canvas shader can
    // read CUSTOM0 and CUSTOM1, which a payload does not hold.
    result.reason = "mesh-format";
    return result;
  }
  const bool flat = (facts.format & kArrayFlagUse2dVertices) != 0;
  if (flat && (facts.format & kDropped) == 0) {
    result.ok = true;
    return result;
  }
  // Decoders expect skin bytes only of a surface with both BONES and WEIGHTS.
  const bool bones = (facts.format & kArrayFormatBones) != 0;
  const bool weights = (facts.format & kArrayFormatWeights) != 0;
  SurfaceLayout layout;
  if (!surface_layout(facts.format, &layout) || bones != weights || (!flat && bones)) {
    result.reason = "mesh-format";
    return result;
  }
  result.ok = true;
  result.convert = true;
  return result;
}

std::uint64_t converted_format(std::uint64_t format) {
  constexpr std::uint64_t kDroppedCustomFormats =
      (std::uint64_t{0x7} << (kArrayCustomFormatBase + 2 * kArrayCustomFormatBits)) |
      (std::uint64_t{0x7} << (kArrayCustomFormatBase + 3 * kArrayCustomFormatBits));
  return (format & ~(kDropped | kDroppedCustomFormats)) | kArrayFlagUse2dVertices;
}

AABB converted_aabb(AABB aabb) {
  aabb.position.z = 0.0f;
  aabb.size.z = 0.0f;
  return aabb;
}

std::size_t converted_attribute_stride(std::uint64_t format) {
  return ((format & kArrayFormatColor) != 0 ? 4u : 0u) +
         ((format & kArrayFormatTexUv) != 0 ? 8u : 0u);
}

void convert_arrays(const SurfaceArrays &arrays, std::vector<std::uint8_t> *vertex,
                    std::vector<std::uint8_t> *attribute) {
  const std::size_t vertices = arrays.vertex_count;
  vertex->resize(vertices * kConvertedPositionStride);
  const SurfaceArray &positions = arrays.positions;
  for (std::size_t i = 0; i < vertices; ++i) {
    // x and y lead a position of either kind.
    __builtin_memcpy(vertex->data() + i * kConvertedPositionStride,
                     positions.data + i * positions.stride, kConvertedPositionStride);
  }
  const SurfaceArray &colors = arrays.colors;
  const SurfaceArray &uvs = arrays.uvs;
  const std::size_t color_bytes = colors.count != 0 ? colors.size : 0;
  const std::size_t stride = color_bytes + (uvs.count != 0 ? uvs.size : 0);
  attribute->resize(vertices * stride);
  for (std::size_t i = 0; i < vertices && stride != 0; ++i) {
    std::uint8_t *const element = attribute->data() + i * stride;
    if (colors.count != 0) {
      __builtin_memcpy(element, colors.data + i * colors.stride, colors.size);
    }
    if (uvs.count != 0) {
      __builtin_memcpy(element + color_bytes, uvs.data + i * uvs.stride, uvs.size);
    }
  }
}

bool convert_region(std::uint64_t source_format, std::uint32_t vertex_count,
                    SurfaceBufferKind kind, std::size_t offset, const std::uint8_t *data,
                    std::size_t size, std::vector<std::uint8_t> *vertex,
                    std::vector<std::uint8_t> *attribute, std::vector<std::uint8_t> *skin,
                    ConvertedRange *out) {
  SurfaceLayout layout;
  if (!surface_layout(source_format, &layout)) {
    return false;
  }
  const std::size_t end = offset + size;
  *out = ConvertedRange{};
  switch (kind) {
    case SurfaceBufferKind::kVertex: {
      const std::size_t stride = layout.position_stride;
      const std::size_t positions = vertex_count * stride;  // the normal block follows
      const std::size_t begin = offset < positions ? offset : positions;
      const std::size_t stop = end < positions ? end : positions;
      if (begin % stride != 0 || stop % stride != 0) {
        return false;
      }
      const std::size_t normal = layout.normal_stride;
      if (end > positions &&
          (normal == 0 || (offset > positions && (offset - positions) % normal != 0) ||
           (end - positions) % normal != 0)) {
        return false;
      }
      for (std::size_t at = begin; at < stop; at += stride) {
        __builtin_memcpy(vertex->data() + at / stride * kConvertedPositionStride,
                         data + (at - offset), kConvertedPositionStride);
      }
      out->offset = begin / stride * kConvertedPositionStride;
      out->size = (stop - begin) / stride * kConvertedPositionStride;
      return true;
    }
    case SurfaceBufferKind::kAttribute: {
      const std::size_t stride = layout.attribute_stride;
      if (stride == 0 || offset % stride != 0 || size % stride != 0) {
        return false;
      }
      const bool colored = (source_format & kArrayFormatColor) != 0;
      const bool textured = (source_format & kArrayFormatTexUv) != 0;
      const std::size_t kept = converted_attribute_stride(source_format);
      for (std::size_t at = offset; at < end; at += stride) {
        std::uint8_t *const element = attribute->data() + at / stride * kept;
        const std::uint8_t *const from = data + (at - offset);
        if (colored) {
          __builtin_memcpy(element, from, 4);
        }
        if (textured) {
          __builtin_memcpy(element + (colored ? 4 : 0), from + layout.uv_offset, 8);
        }
      }
      out->offset = offset / stride * kept;
      out->size = size / stride * kept;
      return true;
    }
    case SurfaceBufferKind::kSkin: {
      const std::size_t stride = layout.skin_stride;
      if (stride == 0 || offset % stride != 0 || size % stride != 0) {
        return false;
      }
      __builtin_memcpy(skin->data() + offset, data, size);
      out->offset = offset;
      out->size = size;
      return true;
    }
    case SurfaceBufferKind::kIndex:
      return false;
  }
  return false;
}

std::string payload_meta(std::int32_t primitive, std::uint64_t format, std::uint32_t vertex_count,
                         std::uint32_t index_count, std::int64_t vertex_bytes,
                         std::int64_t attribute_bytes, std::int64_t skin_bytes,
                         std::int64_t index_bytes) {
  const char *name = mesh_primitive_name(primitive);
  std::string meta = "{\"type\":\"mesh-surface\",\"primitive\":\"";
  meta += name != nullptr ? name : "";
  meta += "\",\"format\":" + std::to_string(format);
  meta += ",\"vertex_count\":" + std::to_string(vertex_count);
  meta += ",\"index_count\":" + std::to_string(index_count);
  meta += ",\"vertex_bytes\":" + std::to_string(vertex_bytes);
  meta += ",\"attribute_bytes\":" + std::to_string(attribute_bytes);
  meta += ",\"skin_bytes\":" + std::to_string(skin_bytes);
  meta += ",\"index_bytes\":" + std::to_string(index_bytes) + "}";
  return meta;
}

std::uint64_t mesh_payload_size(const std::string &meta, std::uint64_t data_bytes) {
  // magic + meta_len + meta + geometry (40 bytes: a 24-byte AABB, a 16-byte uv_scale) + data.
  return sizeof(kMeshPayloadMagic) + 4 + meta.size() + 40 + data_bytes;
}

void payload_header(const std::string &meta, const AABB &aabb, const Vector4 &uv_scale,
                    std::uint64_t data_bytes, std::vector<std::uint8_t> *out) {
  out->clear();
  out->reserve(static_cast<std::size_t>(mesh_payload_size(meta, data_bytes)));
  out->insert(out->end(), kMeshPayloadMagic, kMeshPayloadMagic + sizeof(kMeshPayloadMagic));
  put_u32le(out, static_cast<std::uint32_t>(meta.size()));
  out->insert(out->end(), meta.begin(), meta.end());
  put_f32le(out, aabb.position.x);
  put_f32le(out, aabb.position.y);
  put_f32le(out, aabb.position.z);
  put_f32le(out, aabb.size.x);
  put_f32le(out, aabb.size.y);
  put_f32le(out, aabb.size.z);
  put_f32le(out, uv_scale.x);
  put_f32le(out, uv_scale.y);
  put_f32le(out, uv_scale.z);
  put_f32le(out, uv_scale.w);
}

std::vector<std::uint8_t> encode_payload(std::int32_t primitive, std::uint64_t format,
                                         std::uint32_t vertex_count, std::uint32_t index_count,
                                         const AABB &aabb, const Vector4 &uv_scale,
                                         const std::uint8_t *vertex_data, std::size_t vertex_bytes,
                                         const std::uint8_t *attribute_data,
                                         std::size_t attribute_bytes, const std::uint8_t *skin_data,
                                         std::size_t skin_bytes, const std::uint8_t *index_data,
                                         std::size_t index_bytes) {
  const std::string meta =
      payload_meta(primitive, format, vertex_count, index_count,
                  static_cast<std::int64_t>(vertex_bytes), static_cast<std::int64_t>(attribute_bytes),
                  static_cast<std::int64_t>(skin_bytes), static_cast<std::int64_t>(index_bytes));
  std::vector<std::uint8_t> out;
  const std::uint64_t data_bytes = vertex_bytes + attribute_bytes + skin_bytes + index_bytes;
  payload_header(meta, aabb, uv_scale, data_bytes, &out);
  if (vertex_bytes > 0) {
    out.insert(out.end(), vertex_data, vertex_data + vertex_bytes);
  }
  if (attribute_bytes > 0) {
    out.insert(out.end(), attribute_data, attribute_data + attribute_bytes);
  }
  if (skin_bytes > 0) {
    out.insert(out.end(), skin_data, skin_data + skin_bytes);
  }
  if (index_bytes > 0) {
    out.insert(out.end(), index_data, index_data + index_bytes);
  }
  return out;
}

}  // namespace rs
}  // namespace grc
