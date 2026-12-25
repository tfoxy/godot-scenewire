// The surface reader (rs_surface_reader.h): every attribute combination of both position kinds,
// with and without an index, on buffers laid out here byte by byte as the engine writes them. Each
// element carries a tag of its array and vertex, so an array read at a wrong offset or stride
// shows.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "rs_mesh_payload.h"
#include "rs_surface_reader.h"

namespace {

int g_failures = 0;

#define EXPECT(cond)                                                       \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                        \
    }                                                                      \
  } while (0)

using namespace grc::rs;

// Byte b of array `tag`'s element for vertex v.
std::uint8_t mark(int tag, std::uint32_t v, std::size_t b) {
  return static_cast<std::uint8_t>(tag * 37 + v * 11 + b);
}

void put(std::vector<std::uint8_t> *out, int tag, std::uint32_t v, std::size_t size) {
  for (std::size_t b = 0; b < size; ++b) {
    out->push_back(mark(tag, v, b));
  }
}

enum Tag { kPosition = 1, kNormal, kTangent, kColor, kUv, kUv2, kCustom, kBones, kWeights, kIndex };

struct Surface {
  std::vector<std::uint8_t> vertex, attribute, skin, index;
};

Surface build(std::uint64_t format, std::uint32_t vertices, std::uint32_t indices,
              std::size_t custom_bytes) {
  Surface s;
  const std::size_t position = (format & kArrayFlagUse2dVertices) != 0 ? 8 : 12;
  for (std::uint32_t v = 0; v < vertices; ++v) {
    put(&s.vertex, kPosition, v, position);
  }
  for (std::uint32_t v = 0; v < vertices; ++v) {
    if ((format & kArrayFormatNormal) != 0) put(&s.vertex, kNormal, v, 4);
    if ((format & kArrayFormatTangent) != 0) put(&s.vertex, kTangent, v, 4);
  }
  for (std::uint32_t v = 0; v < vertices; ++v) {
    if ((format & kArrayFormatColor) != 0) put(&s.attribute, kColor, v, 4);
    if ((format & kArrayFormatTexUv) != 0) put(&s.attribute, kUv, v, 8);
    if ((format & kArrayFormatTexUv2) != 0) put(&s.attribute, kUv2, v, 8);
    put(&s.attribute, kCustom, v, custom_bytes);
  }
  const std::size_t bones = (format & kArrayFlagUse8BoneWeights) != 0 ? 16 : 8;
  for (std::uint32_t v = 0; v < vertices; ++v) {
    if ((format & kArrayFormatBones) != 0) put(&s.skin, kBones, v, bones);
    if ((format & kArrayFormatWeights) != 0) put(&s.skin, kWeights, v, bones);
  }
  const std::size_t index_size = vertices <= 65536 ? 2 : 4;
  for (std::uint32_t i = 0; i < indices; ++i) {
    put(&s.index, kIndex, i, index_size);
  }
  return s;
}

SurfaceBuffer buffer(const std::vector<std::uint8_t> &bytes) {
  return {bytes.data(), bytes.size()};
}

bool read(const Surface &s, std::uint64_t format, std::uint32_t vertices, std::uint32_t indices,
          SurfaceArrays *out) {
  return read_surface(format, vertices, indices, buffer(s.vertex), buffer(s.attribute),
                      buffer(s.skin), buffer(s.index), out);
}

// The array is present exactly when `present`, and every element carries its own tag.
bool holds(const SurfaceArray &array, bool present, int tag, std::uint32_t count,
           std::size_t size) {
  if (!present) {
    return array.data == nullptr && array.count == 0;
  }
  if (array.data == nullptr || array.count != count || array.size != size) {
    return false;
  }
  for (std::uint32_t v = 0; v < count; ++v) {
    for (std::size_t b = 0; b < size; ++b) {
      if (array.data[v * array.stride + b] != mark(tag, v, b)) {
        return false;
      }
    }
  }
  return true;
}

constexpr std::uint64_t kVersion = kArrayFormatVersion << kArrayFormatVersionShift;

void check_combinations() {
  constexpr std::uint64_t kBits[] = {kArrayFormatNormal, kArrayFormatTangent, kArrayFormatColor,
                                     kArrayFormatTexUv,  kArrayFormatTexUv2,  kArrayFormatIndex};
  int checked = 0;
  for (std::uint32_t mask = 0; mask < (1u << 6); ++mask) {
    std::uint64_t format = kVersion | kArrayFormatVertex;
    for (std::uint32_t i = 0; i < 6; ++i) {
      if ((mask & (1u << i)) != 0) format |= kBits[i];
    }
    for (const std::uint64_t flat : {std::uint64_t{0}, kArrayFlagUse2dVertices}) {
      for (const std::uint32_t vertices : {1u, 3u, 5u}) {
        const std::uint64_t f = format | flat;
        const bool indexed = (f & kArrayFormatIndex) != 0;
        const std::uint32_t indices = indexed ? 3 * vertices : 0;
        const Surface s = build(f, vertices, indices, 0);
        SurfaceArrays a;
        if (!read(s, f, vertices, indices, &a)) {
          std::fprintf(stderr, "FAIL refused format %llu\n", static_cast<unsigned long long>(f));
          ++g_failures;
          continue;
        }
        ++checked;
        const std::uint32_t components = flat != 0 ? 2 : 3;
        EXPECT(a.layout.position_components == components);
        EXPECT(holds(a.positions, true, kPosition, vertices, components * 4));
        EXPECT(holds(a.normals, (f & kArrayFormatNormal) != 0, kNormal, vertices, 4));
        EXPECT(holds(a.tangents, (f & kArrayFormatTangent) != 0, kTangent, vertices, 4));
        EXPECT(holds(a.colors, (f & kArrayFormatColor) != 0, kColor, vertices, 4));
        EXPECT(holds(a.uvs, (f & kArrayFormatTexUv) != 0, kUv, vertices, 8));
        EXPECT(holds(a.uv2s, (f & kArrayFormatTexUv2) != 0, kUv2, vertices, 8));
        EXPECT(holds(a.bones, false, kBones, vertices, 8));
        EXPECT(holds(a.indices, indexed, kIndex, indices, 2));
      }
    }
  }
  EXPECT(checked == 64 * 2 * 3);
}

void check_custom_and_skin() {
  // CUSTOM0..3 each widen the attribute stride by their own format's size, after UV2.
  constexpr std::size_t kSizes[8] = {4, 4, 4, 8, 4, 8, 12, 16};
  const std::uint64_t base = kVersion | kArrayFormatVertex | kArrayFormatColor | kArrayFormatTexUv |
                             kArrayFormatTexUv2;
  for (std::uint32_t channel = 0; channel < 4; ++channel) {
    for (std::uint64_t custom = 0; custom < 8; ++custom) {
      const std::uint32_t field = kArrayCustomFormatBase + kArrayCustomFormatBits * channel;
      const std::uint64_t f = base | (kArrayFormatCustom0 << channel) | (custom << field);
      const Surface s = build(f, 3, 0, kSizes[custom]);
      SurfaceArrays a;
      EXPECT(read(s, f, 3, 0, &a));
      EXPECT(a.layout.attribute_stride == 20 + kSizes[custom]);
      EXPECT(holds(a.uv2s, true, kUv2, 3, 8));
    }
  }
  for (const std::uint64_t wide : {std::uint64_t{0}, kArrayFlagUse8BoneWeights}) {
    const std::uint64_t f = kVersion | kArrayFormatVertex | kArrayFlagUse2dVertices |
                            kArrayFormatBones | kArrayFormatWeights | wide;
    const Surface s = build(f, 3, 0, 0);
    SurfaceArrays a;
    EXPECT(read(s, f, 3, 0, &a));
    const std::size_t size = wide != 0 ? 16 : 8;
    EXPECT(holds(a.bones, true, kBones, 3, size));
    EXPECT(holds(a.weights, true, kWeights, 3, size));
    EXPECT(a.layout.skin_stride == 2 * size);
  }
}

void check_index_boundary() {
  const std::uint64_t f =
      kVersion | kArrayFormatVertex | kArrayFlagUse2dVertices | kArrayFormatIndex;
  for (const std::uint32_t vertices : {65536u, 65537u}) {
    const Surface s = build(f, vertices, 3, 0);
    SurfaceArrays a;
    EXPECT(read(s, f, vertices, 3, &a));
    EXPECT(holds(a.indices, true, kIndex, 3, vertices == 65536 ? 2 : 4));
    EXPECT(holds(a.positions, true, kPosition, vertices, 8));
  }
}

void check_refusals() {
  const std::uint64_t f = kVersion | kArrayFormatVertex | kArrayFormatNormal | kArrayFormatColor;
  const Surface s = build(f, 3, 0, 0);
  SurfaceArrays a;
  EXPECT(read(s, f, 3, 0, &a));
  // Another format version, compressed attributes, no vertex array.
  EXPECT(!read(s, f & ~kVersion, 3, 0, &a));
  EXPECT(!read(s, f + kVersion, 3, 0, &a));
  EXPECT(!read(s, f | kArrayFlagCompressAttributes, 3, 0, &a));
  EXPECT(!read(s, f | kArrayFlagUsesEmptyVertexArray, 3, 0, &a));
  EXPECT(!read(s, f & ~kArrayFormatVertex, 3, 0, &a));
  // Each buffer must be exactly the size the format and the counts give.
  for (std::size_t i = 0; i < 4; ++i) {
    Surface wrong = s;
    std::vector<std::uint8_t> *const fields[] = {&wrong.vertex, &wrong.attribute, &wrong.skin,
                                                 &wrong.index};
    fields[i]->push_back(0);
    EXPECT(!read(wrong, f, 3, 0, &a));
  }
  EXPECT(!read(s, f, 4, 0, &a));
  // An index count without the index bit.
  Surface counted = s;
  counted.index.assign(6, 0);
  EXPECT(!read(counted, f, 3, 3, &a));
}

}  // namespace

int main() {
  check_combinations();
  check_custom_and_skin();
  check_index_boundary();
  check_refusals();
  if (g_failures != 0) {
    std::fprintf(stderr, "rs_surface_reader_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("rs_surface_reader_test: ok\n");
  return 0;
}
