#include "rs_surface_reader.h"

#include "rs_mesh_payload.h"

namespace grc {
namespace rs {

namespace {

// RS::ArrayCustomFormat, in its order: the element size of each.
constexpr std::size_t kCustomSizes[8] = {4, 4, 4, 8, 4, 8, 12, 16};

SurfaceArray view(const std::uint8_t *data, std::size_t stride, std::size_t size,
                  std::uint32_t count) {
  SurfaceArray out;
  if (count != 0 && size != 0) {
    out.data = data;
    out.stride = stride;
    out.size = size;
    out.count = count;
  }
  return out;
}

}  // namespace

bool surface_layout(std::uint64_t format, SurfaceLayout *out) {
  if (((format >> kArrayFormatVersionShift) & kArrayFormatVersionMask) != kArrayFormatVersion ||
      (format & (kArrayFlagCompressAttributes | kArrayFlagUsesEmptyVertexArray)) != 0 ||
      (format & kArrayFormatVertex) == 0) {
    return false;
  }
  SurfaceLayout layout;
  layout.position_components = (format & kArrayFlagUse2dVertices) != 0 ? 2 : 3;
  layout.position_stride = layout.position_components * sizeof(float);

  if ((format & kArrayFormatNormal) != 0) {
    layout.normal_stride += 4;
  }
  if ((format & kArrayFormatTangent) != 0) {
    layout.tangent_offset = layout.normal_stride;
    layout.normal_stride += 4;
  }

  if ((format & kArrayFormatColor) != 0) {
    layout.attribute_stride += 4;
  }
  if ((format & kArrayFormatTexUv) != 0) {
    layout.uv_offset = layout.attribute_stride;
    layout.attribute_stride += 8;
  }
  if ((format & kArrayFormatTexUv2) != 0) {
    layout.uv2_offset = layout.attribute_stride;
    layout.attribute_stride += 8;
  }
  for (std::uint32_t i = 0; i < 4; ++i) {
    if ((format & (kArrayFormatCustom0 << i)) != 0) {
      const std::uint64_t custom =
          (format >> (kArrayCustomFormatBase + kArrayCustomFormatBits * i)) & 0x7;
      layout.attribute_stride += kCustomSizes[custom];
    }
  }

  layout.bone_count = (format & kArrayFlagUse8BoneWeights) != 0 ? 8 : 4;
  if ((format & kArrayFormatBones) != 0) {
    layout.skin_stride += layout.bone_count * sizeof(std::uint16_t);
  }
  if ((format & kArrayFormatWeights) != 0) {
    layout.weight_offset = layout.skin_stride;
    layout.skin_stride += layout.bone_count * sizeof(std::uint16_t);
  }
  *out = layout;
  return true;
}

bool read_surface(std::uint64_t format, std::uint32_t vertex_count, std::uint32_t index_count,
                  SurfaceBuffer vertex, SurfaceBuffer attribute, SurfaceBuffer skin,
                  SurfaceBuffer index, SurfaceArrays *out) {
  SurfaceLayout layout;
  if (!surface_layout(format, &layout)) {
    return false;
  }
  // 64-bit products of 32-bit counts and small strides: no overflow.
  const std::uint64_t vertices = vertex_count;
  const std::size_t index_size = vertex_count > 0 && vertex_count <= (1u << 16) ? 2 : 4;
  const bool indexed = (format & kArrayFormatIndex) != 0;
  if (vertex.size != vertices * (layout.position_stride + layout.normal_stride) ||
      attribute.size != vertices * layout.attribute_stride ||
      skin.size != vertices * layout.skin_stride ||
      index.size != static_cast<std::uint64_t>(index_count) * index_size ||
      (!indexed && index_count != 0) || (vertex.size != 0 && vertex.data == nullptr) ||
      (attribute.size != 0 && attribute.data == nullptr) ||
      (skin.size != 0 && skin.data == nullptr) || (index.size != 0 && index.data == nullptr)) {
    return false;
  }

  SurfaceArrays arrays;
  arrays.layout = layout;
  arrays.vertex_count = vertex_count;
  const auto has = [format](std::uint64_t bit) { return (format & bit) != 0; };
  const auto element = [vertex_count](bool present, SurfaceBuffer buffer, std::size_t offset,
                                      std::size_t stride, std::size_t size) {
    // An empty buffer (vertex_count 0) has no data to offset.
    return present && vertex_count != 0 ? view(buffer.data + offset, stride, size, vertex_count)
                                        : SurfaceArray{};
  };
  arrays.positions =
      element(true, vertex, 0, layout.position_stride, layout.position_stride);
  const std::size_t normal_block = vertex_count * layout.position_stride;
  arrays.normals =
      element(has(kArrayFormatNormal), vertex, normal_block, layout.normal_stride, 4);
  arrays.tangents = element(has(kArrayFormatTangent), vertex, normal_block + layout.tangent_offset,
                            layout.normal_stride, 4);
  arrays.colors = element(has(kArrayFormatColor), attribute, 0, layout.attribute_stride, 4);
  arrays.uvs = element(has(kArrayFormatTexUv), attribute, layout.uv_offset,
                       layout.attribute_stride, 8);
  arrays.uv2s = element(has(kArrayFormatTexUv2), attribute, layout.uv2_offset,
                        layout.attribute_stride, 8);
  const std::size_t skin_element = layout.bone_count * sizeof(std::uint16_t);
  arrays.bones = element(has(kArrayFormatBones), skin, 0, layout.skin_stride, skin_element);
  arrays.weights = element(has(kArrayFormatWeights), skin, layout.weight_offset,
                           layout.skin_stride, skin_element);
  if (indexed) {
    arrays.indices = view(index.data, index_size, index_size, index_count);
  }
  *out = arrays;
  return true;
}

}  // namespace rs
}  // namespace grc
