// the GRM1 mesh payload encoder
// and D7's format classification, with one payload's bytes written down as a literal expectation
// (header in hex, total length, SHA-256 of the whole payload), derived independently with
// Python's struct + hashlib. G5w/G5e will assert byte equality with a committed golden once the
// wire exists; this test is engine-free and has no golden of its own yet.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "abi.h"
#include "rs_mesh_payload.h"
#include "rs_sha256.h"

namespace {

int g_failures = 0;

#define EXPECT(cond)                                                     \
  do {                                                                   \
    if (!(cond)) {                                                       \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                      \
    }                                                                    \
  } while (0)

std::string hex(const std::uint8_t *data, std::size_t size) {
  static const char kDigits[] = "0123456789abcdef";
  std::string out;
  for (std::size_t i = 0; i < size; ++i) {
    out.push_back(kDigits[data[i] >> 4]);
    out.push_back(kDigits[data[i] & 0xf]);
  }
  return out;
}


using namespace grc::rs;

constexpr std::uint64_t kVersion = kArrayFormatVersion << kArrayFormatVersionShift;

// A surface as the engine lays it out (rs_surface_reader.h): every element carries its array and
// vertex, so a converted byte taken from the wrong place shows.
struct Buffers {
  std::vector<std::uint8_t> vertex, attribute, skin, index;
};

void put(std::vector<std::uint8_t> *out, int tag, std::uint32_t v, std::size_t size) {
  for (std::size_t b = 0; b < size; ++b) {
    out->push_back(static_cast<std::uint8_t>(tag * 37 + v * 11 + b));
  }
}

Buffers build(std::uint64_t format, std::uint32_t vertices, std::uint32_t indices) {
  Buffers s;
  const std::size_t position = (format & kArrayFlagUse2dVertices) != 0 ? 8 : 12;
  for (std::uint32_t v = 0; v < vertices; ++v) put(&s.vertex, 1, v, position);
  for (std::uint32_t v = 0; v < vertices; ++v) {
    if ((format & kArrayFormatNormal) != 0) put(&s.vertex, 2, v, 4);
    if ((format & kArrayFormatTangent) != 0) put(&s.vertex, 3, v, 4);
  }
  for (std::uint32_t v = 0; v < vertices; ++v) {
    if ((format & kArrayFormatColor) != 0) put(&s.attribute, 4, v, 4);
    if ((format & kArrayFormatTexUv) != 0) put(&s.attribute, 5, v, 8);
    if ((format & kArrayFormatTexUv2) != 0) put(&s.attribute, 6, v, 8);
  }
  for (std::uint32_t v = 0; v < vertices; ++v) {
    if ((format & kArrayFormatBones) != 0) put(&s.skin, 8, v, 8);
    if ((format & kArrayFormatWeights) != 0) put(&s.skin, 9, v, 8);
  }
  for (std::uint32_t i = 0; i < indices; ++i) put(&s.index, 10, i, vertices <= 65536 ? 2 : 4);
  return s;
}

std::vector<std::uint8_t> payload_of(std::uint64_t format, std::uint32_t vertices,
                                     std::uint32_t indices, const Buffers &s) {
  return encode_payload(3, format, vertices, indices, {{1, 2, 0}, {3, 4, 0}}, {},
                        s.vertex.data(), s.vertex.size(), s.attribute.data(), s.attribute.size(),
                        s.skin.data(), s.skin.size(), s.index.data(), s.index.size());
}

Buffers converted(std::uint64_t format, std::uint32_t vertices, std::uint32_t indices,
                  const Buffers &s) {
  SurfaceArrays arrays;
  EXPECT(read_surface(format, vertices, indices, {s.vertex.data(), s.vertex.size()},
                      {s.attribute.data(), s.attribute.size()}, {s.skin.data(), s.skin.size()},
                      {s.index.data(), s.index.size()}, &arrays));
  Buffers out;
  convert_arrays(arrays, &out.vertex, &out.attribute);
  out.skin = s.skin;
  out.index = s.index;
  return out;
}

SurfaceClassification classified(std::uint64_t format, std::int64_t blend_shape_bytes = 0) {
  SurfaceFacts facts;
  facts.primitive = 3;
  facts.format = format;
  facts.vertex_count = 3;
  facts.blend_shape_data_bytes = blend_shape_bytes;
  return classify_surface(facts);
}

void check_conversion_policy() {
  const std::uint64_t flat = kVersion | kArrayFormatVertex | kArrayFlagUse2dVertices;
  const std::uint64_t deep = kVersion | kArrayFormatVertex;
  EXPECT(classified(flat).ok && !classified(flat).convert);
  EXPECT(classified(deep).ok && classified(deep).convert);
  for (const std::uint64_t bit : {kArrayFormatNormal, kArrayFormatTangent, kArrayFormatTexUv2,
                                  kArrayFormatCustom2, kArrayFormatCustom3}) {
    EXPECT(classified(flat | bit).ok && classified(flat | bit).convert);
    EXPECT(classified(deep | bit).ok && classified(deep | bit).convert);
    // A layout of another version is not read, so not converted.
    EXPECT(!classified((flat | bit) & ~kVersion).ok);
  }
  // A surface accepted as it is needs no version.
  EXPECT(classified(flat & ~kVersion).ok);
  for (const std::uint64_t bit :
       {kArrayFormatCustom0, kArrayFormatCustom1, kArrayFlagCompressAttributes}) {
    EXPECT(classified(flat | bit).reason == "mesh-format");
    EXPECT(classified(deep | bit).reason == "mesh-format");
  }
  // Decoders expect skin bytes only with both bits: a converted surface with one is refused.
  for (const std::uint64_t bit : {kArrayFormatBones, kArrayFormatWeights}) {
    EXPECT(classified(flat | bit).ok);
    EXPECT(classified(flat | kArrayFormatNormal | bit).reason == "mesh-format");
    EXPECT(classified(deep | bit).reason == "mesh-format");
  }
  const std::uint64_t skin = kArrayFormatBones | kArrayFormatWeights;
  EXPECT(classified(flat | kArrayFormatNormal | skin).ok &&
         classified(flat | kArrayFormatNormal | skin).convert);
  EXPECT(classified(deep | skin).reason == "mesh-format");
  EXPECT(classified(deep, 16).reason == "mesh-blend-shapes");

  // Only the named bits go: CUSTOM2's and CUSTOM3's format fields with their channels.
  const std::uint64_t fields = (std::uint64_t{7} << 19) | (std::uint64_t{7} << 22);
  const std::uint64_t others = kVersion | kArrayFormatVertex | kArrayFormatColor |
                               kArrayFlagUseDynamicUpdate | (std::uint64_t{5} << 13);
  EXPECT(converted_format(others | fields | kArrayFormatNormal | kArrayFormatTangent |
                          kArrayFormatTexUv2 | kArrayFormatCustom2 | kArrayFormatCustom3) ==
         (others | kArrayFlagUse2dVertices));
  const grc::AABB deep_box = converted_aabb({{1, 2, 3}, {4, 5, 6}});
  EXPECT(deep_box.position.x == 1 && deep_box.position.y == 2 && deep_box.position.z == 0);
  EXPECT(deep_box.size.x == 4 && deep_box.size.y == 5 && deep_box.size.z == 0);
}

// The converted payload of every attribute combination is the payload of the same mesh in 2D.
void check_converted_bytes() {
  constexpr std::uint64_t kBits[] = {kArrayFormatNormal, kArrayFormatTangent, kArrayFormatColor,
                                     kArrayFormatTexUv,  kArrayFormatTexUv2,  kArrayFormatIndex};
  constexpr std::uint64_t kKept = kArrayFormatColor | kArrayFormatTexUv | kArrayFormatIndex;
  for (std::uint32_t mask = 0; mask < (1u << 6); ++mask) {
    std::uint64_t format = kVersion | kArrayFormatVertex;
    for (std::uint32_t i = 0; i < 6; ++i) {
      if ((mask & (1u << i)) != 0) format |= kBits[i];
    }
    const std::uint64_t flat =
        kVersion | kArrayFormatVertex | kArrayFlagUse2dVertices | (format & kKept);
    for (const std::uint32_t vertices : {1u, 3u, 5u}) {
      const std::uint32_t indices = (format & kArrayFormatIndex) != 0 ? 3 : 0;
      const Buffers out =
          converted(format, vertices, indices, build(format, vertices, indices));
      EXPECT(converted_format(format) == flat);
      EXPECT(payload_of(converted_format(format), vertices, indices, out) ==
             payload_of(flat, vertices, indices, build(flat, vertices, indices)));
    }
  }
}

void check_index_boundary() {
  const std::uint64_t format = kVersion | kArrayFormatVertex | kArrayFormatIndex;
  const std::uint64_t flat = format | kArrayFlagUse2dVertices;
  for (const std::uint32_t vertices : {65536u, 65537u}) {
    const Buffers out = converted(format, vertices, 3, build(format, vertices, 3));
    EXPECT(out.index.size() == (vertices == 65536 ? 6u : 12u));
    EXPECT(payload_of(flat, vertices, 3, out) ==
           payload_of(flat, vertices, 3, build(flat, vertices, 3)));
  }
}

// Region writes of the engine's buffers: whole elements convert, anything else is turned down with
// nothing written.
void check_converted_regions() {
  const std::uint64_t format = kVersion | kArrayFormatVertex | kArrayFormatNormal |
                               kArrayFormatTangent | kArrayFormatColor | kArrayFormatTexUv |
                               kArrayFormatTexUv2 | kArrayFormatIndex;
  constexpr std::uint32_t kVertices = 5;
  const Buffers source = build(format, kVertices, 3);
  const Buffers start = converted(format, kVertices, 3, source);
  // Engine strides: position 12, normal and tangent 8, attribute 20; converted 8 and 12.
  struct Case {
    SurfaceBufferKind kind;
    std::size_t offset, size;
    bool whole;
    std::size_t out_offset, out_size;
  };
  constexpr SurfaceBufferKind kVertex = SurfaceBufferKind::kVertex;
  constexpr SurfaceBufferKind kAttribute = SurfaceBufferKind::kAttribute;
  const Case cases[] = {
      {kVertex, 0, 100, true, 0, 40},      // the whole buffer
      {kVertex, 12, 24, true, 8, 16},      // two positions
      {kVertex, 0, 60, true, 0, 40},       // the position block
      {kVertex, 60, 40, true, 40, 0},      // the normal block: nothing kept
      {kVertex, 68, 8, true, 40, 0},       // one normal/tangent element
      {kVertex, 48, 20, true, 32, 8},      // the last position and the first normal element
      {kVertex, 4, 8, false, 0, 0},        // part of two positions
      {kVertex, 0, 4, false, 0, 0},        //
      {kVertex, 64, 8, false, 0, 0},       // part of a normal element
      {kVertex, 60, 4, false, 0, 0},       //
      {kVertex, 48, 16, false, 0, 0},      // a whole position and half a normal element
      {kAttribute, 0, 100, true, 0, 60},   // the whole buffer
      {kAttribute, 20, 40, true, 12, 24},  // two elements
      {kAttribute, 4, 20, false, 0, 0},    //
      {kAttribute, 20, 24, false, 0, 0},   //
      {SurfaceBufferKind::kIndex, 0, 6, false, 0, 0},
  };
  // Other bytes than the surface was built with.
  std::vector<std::uint8_t> data(100);
  for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(200 + i);
  for (const Case &c : cases) {
    Buffers kept = start;
    ConvertedRange range;
    const bool whole = convert_region(format, kVertices, c.kind, c.offset, data.data(), c.size,
                                      &kept.vertex, &kept.attribute, &kept.skin, &range);
    EXPECT(whole == c.whole);
    // The engine's buffer after the write, converted whole, is what the kept one holds.
    Buffers written = source;
    if (c.whole) {
      std::vector<std::uint8_t> &field =
          c.kind == kVertex ? written.vertex : written.attribute;
      std::memcpy(field.data() + c.offset, data.data(), c.size);
      EXPECT(range.offset == c.out_offset && range.size == c.out_size);
    }
    const Buffers expected = converted(format, kVertices, 3, written);
    EXPECT(kept.vertex == expected.vertex && kept.attribute == expected.attribute &&
           kept.index == expected.index);
  }

  // Skin of a converted 2D surface goes in as it is, by whole vertices.
  const std::uint64_t skinned = kVersion | kArrayFormatVertex | kArrayFlagUse2dVertices |
                                kArrayFormatNormal | kArrayFormatBones | kArrayFormatWeights;
  Buffers kept = converted(skinned, 3, 0, build(skinned, 3, 0));
  const Buffers before = kept;
  ConvertedRange range;
  EXPECT(!convert_region(skinned, 3, SurfaceBufferKind::kSkin, 8, data.data(), 16, &kept.vertex,
                         &kept.attribute, &kept.skin, &range));
  EXPECT(kept.skin == before.skin);
  EXPECT(convert_region(skinned, 3, SurfaceBufferKind::kSkin, 16, data.data(), 32, &kept.vertex,
                        &kept.attribute, &kept.skin, &range));
  EXPECT(range.offset == 16 && range.size == 32 &&
         std::memcmp(kept.skin.data() + 16, data.data(), 32) == 0);
}

}  // namespace

int main() {
  using grc::AABB;
  using grc::Vector3;
  using grc::Vector4;

  // Primitive names (servers/rendering_server.h:357-364).
  EXPECT(std::strcmp(mesh_primitive_name(0), "points") == 0);
  EXPECT(std::strcmp(mesh_primitive_name(3), "triangles") == 0);
  EXPECT(std::strcmp(mesh_primitive_name(4), "triangle_strip") == 0);
  EXPECT(mesh_primitive_name(5) == nullptr);  // PRIMITIVE_MAX
  EXPECT(mesh_primitive_name(-1) == nullptr);

  // D7: a surface as it is, with no format version bits: 2D positions, no compressed attributes,
  // no blend shapes, and only the VERTEX/COLOR/TEX_UV/BONES/WEIGHTS/INDEX format bits. Anything
  // else here is of no version that converts.
  SurfaceFacts facts;
  facts.primitive = 3;
  facts.format = kArrayFormatVertex | kArrayFlagUse2dVertices;
  facts.vertex_count = 3;
  EXPECT(classify_surface(facts).ok);

  SurfaceFacts not_2d = facts;
  not_2d.format = kArrayFormatVertex;  // no ARRAY_FLAG_USE_2D_VERTICES
  SurfaceClassification c = classify_surface(not_2d);
  EXPECT(!c.ok && c.reason == "mesh-format");

  SurfaceFacts compressed = facts;
  compressed.format |= kArrayFlagCompressAttributes;
  c = classify_surface(compressed);
  EXPECT(!c.ok && c.reason == "mesh-format");

  SurfaceFacts with_normal = facts;
  with_normal.format |= kArrayFormatNormal;
  c = classify_surface(with_normal);
  EXPECT(!c.ok && c.reason == "mesh-format");

  SurfaceFacts with_uv2 = facts;
  with_uv2.format |= kArrayFormatTexUv2;
  c = classify_surface(with_uv2);
  EXPECT(!c.ok && c.reason == "mesh-format");

  SurfaceFacts with_custom = facts;
  with_custom.format |= kArrayFormatCustom0;
  c = classify_surface(with_custom);
  EXPECT(!c.ok && c.reason == "mesh-format");

  SurfaceFacts bad_primitive = facts;
  bad_primitive.primitive = 5;  // PRIMITIVE_MAX
  c = classify_surface(bad_primitive);
  EXPECT(!c.ok && c.reason == "mesh-format");

  SurfaceFacts blend_shapes = facts;
  blend_shapes.blend_shape_data_bytes = 12;
  c = classify_surface(blend_shapes);
  EXPECT(!c.ok && c.reason == "mesh-blend-shapes");

  // Blend-shapes is checked ahead of a disallowed format bit: the contract names it as its own
  // typed refusal, independent of D7's format rule.
  SurfaceFacts both = not_2d;
  both.blend_shape_data_bytes = 12;
  c = classify_surface(both);
  EXPECT(c.reason == "mesh-blend-shapes");

  // COLOR, TEX_UV, BONES+WEIGHTS and INDEX are all allowed alongside VERTEX.
  SurfaceFacts full = facts;
  full.format |= kArrayFormatColor | kArrayFormatTexUv | kArrayFormatBones | kArrayFormatWeights |
                 kArrayFormatIndex;
  EXPECT(classify_surface(full).ok);

  // A literal GRM1 payload: one triangle, 2D positions only, no attribute/skin/index buffers.
  // Bytes computed independently with Python's struct + hashlib.
  const std::vector<std::uint8_t> vertex(24, 0xab);
  const std::uint64_t format = kArrayFormatVertex | kArrayFlagUse2dVertices;
  const AABB aabb{Vector3{1.5f, -2.25f, 0.0f}, Vector3{10.125f, 20.5f, 0.0f}};
  const Vector4 uv_scale{1.0f, 2.5f, -3.0f, 0.5f};
  const std::vector<std::uint8_t> payload =
      encode_payload(3, format, 3, 0, aabb, uv_scale, vertex.data(), vertex.size(), nullptr, 0,
                     nullptr, 0, nullptr, 0);
  const char *kHeaderHex =
      "47524d310d0a1a0aa70000007b2274797065223a226d6573682d73757266616365222c227072696d6974697665"
      "223a22747269616e676c6573222c22666f726d6174223a33333535343433332c227665727465785f636f756e74"
      "223a332c22696e6465785f636f756e74223a302c227665727465785f6279746573223a32342c2261747472696275"
      "74655f6279746573223a302c22736b696e5f6279746573223a302c22696e6465785f6279746573223a307d0000c0"
      "3f000010c000000000000022410000a441000000000000803f00002040000040c00000003f";
  const char *kSha256 = "068af5875c4b2b977a608cd013d2065451b49d2741434fb17006b456216f14d8";
  EXPECT(payload.size() == 243);
  const std::size_t header = payload.size() - vertex.size();
  if (hex(payload.data(), header) != kHeaderHex) {
    std::fprintf(stderr, "FAIL header: %s\n", hex(payload.data(), header).c_str());
    ++g_failures;
  }
  EXPECT(std::memcmp(payload.data() + header, vertex.data(), vertex.size()) == 0);
  const std::string digest = grc::sha256_hex(payload.data(), payload.size());
  if (digest != kSha256) {
    std::fprintf(stderr, "FAIL sha256: %s want %s\n", digest.c_str(), kSha256);
    ++g_failures;
  }

  // The split form the hook uses: header (meta + geometry), then the data appended.
  const std::string meta = payload_meta(3, format, 3, 0, static_cast<std::int64_t>(vertex.size()),
                                        0, 0, 0);
  std::vector<std::uint8_t> split;
  payload_header(meta, aabb, uv_scale, vertex.size(), &split);
  EXPECT(split.size() == header);
  split.insert(split.end(), vertex.begin(), vertex.end());
  EXPECT(split == payload);
  EXPECT(mesh_payload_size(meta, vertex.size()) == payload.size());

  check_conversion_policy();
  check_converted_bytes();
  check_index_boundary();
  check_converted_regions();

  if (g_failures != 0) {
    std::fprintf(stderr, "rs_mesh_payload_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("rs_mesh_payload_test: ok\n");
  return 0;
}
