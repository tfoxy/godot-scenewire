// Logical arrays of an engine mesh surface, from its format, counts and buffers (SurfaceData, or
// a mesh_get_surface read-back). Engine-free and without a copy: each array is a view into the
// caller's buffers. It knows nothing of canvases or of a wire payload, so any writer of mesh data
// can use it.
//
// Layout, the same in both supported engines (4.5.1 servers/rendering_server.cpp and 4.7.2
// servers/rendering/rendering_server.cpp: mesh_surface_make_offsets_from_format for offsets and
// strides, mesh_create_surface_data_from_arrays for the buffer sizes):
//
//   vertex     all positions (2 or 3 x f32), then all normal/tangent elements (each 4 bytes: two
//              u16 octahedral values; a normal before its tangent)
//   attribute  per vertex: colour (RGBA8), UV (2 x f32), UV2 (2 x f32), CUSTOM0..3
//   skin       per vertex: bones (4 or 8 x u16), then weights (4 or 8 x u16 unorm)
//   index      u16 while vertex_count <= 65536, else u32
//
// The layout is that of the format version in the format bits. Only the current version (1), the
// one both engines' mesh storage takes, is read. Compressed attributes (another encoding) and the
// empty vertex array are not read either.
#ifndef GRC_RS_SURFACE_READER_H
#define GRC_RS_SURFACE_READER_H

#include <cstddef>
#include <cstdint>

namespace grc {
namespace rs {

// RS::ArrayFormat's version field (ARRAY_FLAG_FORMAT_VERSION_SHIFT and _MASK) and the value
// ARRAY_FLAG_FORMAT_VERSION_2 puts in it.
constexpr std::uint32_t kArrayFormatVersionShift = 35;
constexpr std::uint64_t kArrayFormatVersionMask = 0xFF;
constexpr std::uint64_t kArrayFormatVersion = 1;

// RS::ArrayFormat's custom-channel format fields: 3 bits each from bit 13.
constexpr std::uint32_t kArrayCustomFormatBase = 13;
constexpr std::uint32_t kArrayCustomFormatBits = 3;

struct SurfaceBuffer {
  const std::uint8_t *data = nullptr;
  std::size_t size = 0;
};

// One logical array: element i is the `size` bytes at data + i * stride. Absent: data == nullptr
// and count == 0.
struct SurfaceArray {
  const std::uint8_t *data = nullptr;
  std::size_t stride = 0;
  std::size_t size = 0;
  std::uint32_t count = 0;
};

// The strides and element offsets one format gives, without the counts.
struct SurfaceLayout {
  std::uint32_t position_components = 0;  // 2 or 3
  std::size_t position_stride = 0;
  std::size_t normal_stride = 0;     // normal and tangent together
  std::size_t attribute_stride = 0;  // colour, UV, UV2 and every custom channel
  std::size_t skin_stride = 0;
  // Offsets within one normal/tangent, attribute or skin element (meaningful when the array is
  // present).
  std::size_t tangent_offset = 0;
  std::size_t uv_offset = 0;
  std::size_t uv2_offset = 0;
  std::size_t weight_offset = 0;
  std::uint32_t bone_count = 0;  // 4 or 8
};

struct SurfaceArrays {
  SurfaceLayout layout;
  std::uint32_t vertex_count = 0;
  SurfaceArray positions;  // layout.position_components x f32
  SurfaceArray normals;
  SurfaceArray tangents;
  SurfaceArray colors;
  SurfaceArray uvs;
  SurfaceArray uv2s;
  SurfaceArray bones;
  SurfaceArray weights;
  SurfaceArray indices;  // size 2 or 4; count is the index count
};

// The layout `format` gives, or false when it is not one this reader reads.
bool surface_layout(std::uint64_t format, SurfaceLayout *out);

// The arrays of one surface. False, with `out` untouched, when the layout is not read or a
// buffer's size is not the one the format and the counts give.
bool read_surface(std::uint64_t format, std::uint32_t vertex_count, std::uint32_t index_count,
                  SurfaceBuffer vertex, SurfaceBuffer attribute, SurfaceBuffer skin,
                  SurfaceBuffer index, SurfaceArrays *out);

}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_SURFACE_READER_H
