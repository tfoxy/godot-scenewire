#include "rs_texture_preview.h"
#include "rs_sha256.h"

#include <algorithm>
#include <array>
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace grc;
namespace {
int passed = 0, failed = 0;
#define EXPECT(condition) do { if (condition) { ++passed; } else { \
  ++failed; std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); } } while (0)

std::vector<std::uint8_t> synthetic(unsigned w, unsigned h) {
  std::vector<std::uint8_t> p(std::size_t(w) * h * 4);
  for (std::size_t i = 0; i < p.size(); ++i) p[i] = (i * 73 + (i / 4) * 19) % 256;
  return p;
}

void readers() {
  struct Case {
    int format;
    std::vector<std::uint8_t> source;
    std::array<std::uint8_t, 4> expected;
  };
  const Case cases[] = {
    {0, {37}, {37,37,37,255}}, {1, {37,64}, {37,37,37,128}},
    {2, {37}, {37,0,0,255}}, {3, {37,55}, {37,55,0,255}},
    {4, {37,55,99}, {37,55,99,255}}, {5, {37,55,99,64}, {37,55,99,128}},
    {14, {0,0x38, 0,0xbc, 0,0x40}, {128,0,255,255}},
    {15, {0,0x38, 0,0x34, 0,0x3c, 0,0x34}, {128,64,255,128}},
    {14, {1,0, 0,0x7c, 0,0xfc}, {0,255,0,255}},
    {14, {0,0x7e, 0,0, 0,0x80}, {0,0,0,255}},
  };
  for (const auto &c : cases) {
    rs::TexturePreview out;
    EXPECT(rs::texture_preview(c.source.data(), c.source.size(), c.format, 1, 1, 1,
                               std::nullopt, &out));
    EXPECT(out.rgba == std::vector<std::uint8_t>(c.expected.begin(), c.expected.end()));
  }
  rs::TexturePreview out;
  // RGB at half-integer means rounds to even, including under a changed rounding mode.
  const std::vector<std::uint8_t> ties{0,1,2,255, 1,2,3,255};
  EXPECT(rs::texture_preview(ties.data(), ties.size(), 5, 2, 1, 1, std::nullopt, &out));
  EXPECT((out.rgba == std::vector<std::uint8_t>{0,2,2,255}));
  const int old = std::fegetround();
  std::fesetround(FE_UPWARD);
  EXPECT(rs::texture_preview(ties.data(), ties.size(), 5, 2, 1, 1, std::nullopt, &out));
  std::fesetround(old);
  EXPECT((out.rgba == std::vector<std::uint8_t>{0,2,2,255}));
  const std::vector<std::uint8_t> hidden{255,55,123,0, 11,77,155,0};
  EXPECT(rs::texture_preview(hidden.data(), hidden.size(), 5, 2, 1, 1, std::nullopt, &out));
  EXPECT((out.rgba == std::vector<std::uint8_t>{0,0,0,0}));
  const std::vector<std::uint8_t> weighted{255,0,0,0, 11,77,155,255};
  EXPECT(rs::texture_preview(weighted.data(), weighted.size(), 5, 2, 1, 1, std::nullopt, &out));
  EXPECT((out.rgba == std::vector<std::uint8_t>{11,77,155,180}));
}

void regions() {
  using Key = std::array<std::uint32_t, 4>;
  EXPECT(rs::preview_region_key(9.75,7.5,-4.5,-3.25,10,8) == rs2::PreviewRegion(Key{5,4,5,4}));
  EXPECT(rs::preview_region_key(-1.5,-2.5,4,5,10,8) == rs2::PreviewRegion(Key{0,0,3,3}));
  EXPECT(rs::preview_region_key(8.25,6.75,5,4,10,8) == rs2::PreviewRegion(Key{8,6,2,2}));
  EXPECT(!rs::preview_region_key(12,0,1,1,10,8));
  EXPECT(!rs::preview_region_key(0,0,0,0,10,8));
  EXPECT(!rs::preview_region_key(std::numeric_limits<double>::infinity(),0,1,1,10,8));
  const auto source = synthetic(67,35);
  const Key key{50,20,17,15};
  std::vector<std::uint8_t> crop;
  for (unsigned y = 20; y < 35; ++y) {
    const auto first = source.begin() + (y * 67 + 50) * 4;
    crop.insert(crop.end(), first, first + 17 * 4);
  }
  rs::TexturePreview region, page;
  EXPECT(rs::texture_preview(source.data(),source.size(),5,67,35,16,key,&region));
  EXPECT(rs::texture_preview(crop.data(),crop.size(),5,17,15,16,std::nullopt,&page));
  EXPECT(region.width == page.width && region.height == page.height && region.rgba == page.rgba);
  EXPECT(!rs::texture_preview(source.data(),source.size(),5,67,35,16,Key{66,34,2,2},&region));
  EXPECT(!rs::texture_preview(source.data(),source.size(),5,67,35,16,Key{0,0,0,1},&region));
  EXPECT(!rs::texture_preview(source.data(),source.size()-1,5,67,35,16,std::nullopt,&region));
  EXPECT(!rs::texture_preview(source.data(),source.size(),6,67,35,16,std::nullopt,&region));
  EXPECT(!rs::texture_preview(source.data(),source.size(),5,67,35,0,std::nullopt,&region));
  EXPECT(!rs::texture_preview(source.data(),source.size(),5,67,35,65,std::nullopt,&region));
  EXPECT(!rs::texture_preview(source.data(),source.size(),5,0,35,16,std::nullopt,&region));
}

void small_opaque() {
  for (const unsigned n : {1u,10u,24u,63u}) {
    const auto size = n < 32 ? 32u : 64u;
    std::vector<std::uint8_t> pixels(n*n*4,127);
    for (std::size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 255;
    rs::TexturePreview out;
    EXPECT(rs::texture_preview(pixels.data(),pixels.size(),5,n,n,size,std::nullopt,&out));
    EXPECT(out.width == n && out.height == n);
    EXPECT(out.rgba == pixels);
  }
}

// The reduction one texel at a time in 64-bit sums: what every row loop must equal, byte for byte.
std::uint8_t nearest_even(double x) {
  const double q = std::floor(x), r = x - q;
  return static_cast<std::uint8_t>(q + (r > .5 || (r == .5 && std::fmod(q, 2.) != 0.)));
}

std::vector<std::uint8_t> by_texel(const std::vector<std::uint8_t> &pixels, int format, unsigned width,
                                   std::array<std::uint32_t, 4> box, unsigned pw, unsigned ph) {
  const std::size_t channels = format == 5 ? 4 : format - 1;  // R8, RG8, RGB8, RGBA8
  const auto edge = [](std::uint64_t i, std::uint64_t n, std::uint64_t d) { return (2 * i * n + d) / (2 * d); };
  std::vector<std::uint8_t> out;
  for (unsigned by = 0; by < ph; ++by) {
    for (unsigned bx = 0; bx < pw; ++bx) {
      std::uint64_t sum[4] = {}, count = 0;
      for (auto y = edge(by, box[3], ph); y < edge(by + 1, box[3], ph); ++y) {
        for (auto x = edge(bx, box[2], pw); x < edge(bx + 1, box[2], pw); ++x, ++count) {
          const auto *p = pixels.data() + ((y + box[1]) * width + x + box[0]) * channels;
          const std::uint64_t alpha = channels == 4 ? p[3] : 255;
          for (std::size_t c = 0; c < std::min<std::size_t>(channels, 3); ++c) sum[c] += p[c] * alpha;
          sum[3] += alpha;
        }
      }
      for (int c = 0; c < 3; ++c) out.push_back(sum[3] ? nearest_even(double(sum[c]) / sum[3]) : 0);
      out.push_back(nearest_even(255 * std::sqrt(double(sum[3]) / (255. * count))));
    }
  }
  return out;
}

void row_loops() {
  std::mt19937 rng(20261222);
  const auto pick = [&rng](unsigned lo, unsigned hi) {
    return static_cast<unsigned>(lo + rng() % (hi - lo + 1));
  };
  const auto compare = [](const std::vector<std::uint8_t> &pixels, int format, unsigned w, unsigned h,
                          unsigned size, rs2::PreviewRegion region) {
    rs::TexturePreview out;
    if (!rs::texture_preview(pixels.data(), pixels.size(), format, w, h, size, region, &out)) return false;
    const auto box = region.value_or(std::array<std::uint32_t, 4>{0, 0, w, h});
    return out.rgba == by_texel(pixels, format, w, box, out.width, out.height);
  };
  for (const int format : {2, 3, 4, 5}) {
    const std::size_t channels = format == 5 ? 4 : format - 1;
    for (int i = 0; i < 400; ++i) {
      const unsigned w = i % 8 == 0 ? 1 : pick(1, 300), h = i % 8 == 1 ? 1 : pick(1, 90);
      std::vector<std::uint8_t> pixels(std::size_t(w) * h * channels);
      for (auto &v : pixels) v = static_cast<std::uint8_t>(rng());
      if (channels == 4 && i % 4 != 0) {
        // Whole transparent images, transparent texels among opaque ones, and opaque images.
        for (std::size_t p = 3; p < pixels.size(); p += 4)
          pixels[p] = i % 4 == 1 ? 0 : i % 4 == 2 ? (rng() % 2 ? 255 : 0) : 255;
      }
      rs2::PreviewRegion region;
      if (i % 3 == 0) {
        const unsigned x = pick(0, w - 1), y = pick(0, h - 1);
        const unsigned rw = pick(1, w - x), rh = pick(1, h - y);
        region = std::array<std::uint32_t, 4>{x, y, rw, rh};
      }
      EXPECT(compare(pixels, format, w, h, pick(1, 64), region));
    }
    // The longest row that fits 32-bit sums, and the first that does not, at the largest values.
    for (const unsigned w : {66051u, 66052u, 140000u}) {
      const std::vector<std::uint8_t> white(std::size_t(w) * channels, 255);
      EXPECT(compare(white, format, w, 1, 1, std::nullopt));
    }
  }
}

void goldens();
}  // namespace

int main(int argc, char **argv) {
  // A raw-body probe permits independent reference comparison without bundling texture assets.
  if (argc == 7 && std::string(argv[1]) == "--rgba") {
    std::ifstream file(argv[2],std::ios::binary);
    const std::vector<std::uint8_t> pixels((std::istreambuf_iterator<char>(file)),{});
    rs::TexturePreview out;
    if (!rs::texture_preview(pixels.data(),pixels.size(),5,std::stoul(argv[3]),std::stoul(argv[4]),
                             std::stoul(argv[5]),std::nullopt,&out)) return 2;
    std::ofstream dest(argv[6],std::ios::binary);
    dest.write(reinterpret_cast<const char *>(out.rgba.data()),out.rgba.size());
    return dest ? 0 : 3;
  }
  readers(); regions(); small_opaque(); row_loops(); goldens();
  std::printf("texture preview: %d passed, %d failed\n",passed,failed);
  return failed ? 1 : 0;
}

namespace {
void goldens() {
  // SHA-256 pins every output byte of independently generated reference bodies.
  struct Golden { unsigned w,h,size,pw,ph; const char *hash; };
  const Golden cases[] = {
    {67,35,16,16,8,"6a746926955e603ea39360a8e0798ec2d58d69b7880037da6bf62c09d4c8c8a7"},
    {67,35,32,32,17,"e101f2a5ca7dcf6be3ee55171162e585eac963a6b75c4672b91b436fe173490a"},
    {67,35,64,64,33,"9893d4c99ec135d03b972fb8539f57af18c2615e35ba1a4de88f67017c15eaa8"},
    {1,67,16,1,16,"779e3a41ab2964012c12cfc5e3a55783cbc939c2a0e2fb9379b3e25c8e95dd97"},
    {1,67,32,1,32,"0724715ecb5a37af135a3657566aaf643a88b5f062d7f356034fc5ab9f9d1ea2"},
    {1,67,64,1,64,"d1184ba30fcda7480b94677471213583799591df2e7062d525775b0e8a23c948"},
    {67,1,16,16,1,"779e3a41ab2964012c12cfc5e3a55783cbc939c2a0e2fb9379b3e25c8e95dd97"},
    {67,1,32,32,1,"0724715ecb5a37af135a3657566aaf643a88b5f062d7f356034fc5ab9f9d1ea2"},
    {67,1,64,64,1,"d1184ba30fcda7480b94677471213583799591df2e7062d525775b0e8a23c948"},
    {5,3,16,5,3,"352963a9e4aabfb0f9e4cc0e0194e43516cefe0585276a195d0d16d278306662"},
    {5,3,32,5,3,"352963a9e4aabfb0f9e4cc0e0194e43516cefe0585276a195d0d16d278306662"},
    {5,3,64,5,3,"352963a9e4aabfb0f9e4cc0e0194e43516cefe0585276a195d0d16d278306662"},
    {32,3,16,16,2,"5174f4cc6b51c8f3f820ec12e8816584055adac84888a79aa6487ebbc8f6d2a1"},
    {32,3,32,32,3,"cd8f90e4cc5e7fc2273b8a4b4750396aab358c85d2c85d448a5eb18ea6920e73"},
    {32,3,64,32,3,"cd8f90e4cc5e7fc2273b8a4b4750396aab358c85d2c85d448a5eb18ea6920e73"},
    {32,5,16,16,2,"fb7ea9807f4198db547a176b42cdea2bfde0353055fab41ce9d757f9f7084b90"},
    {32,5,32,32,5,"ea37dba594a205e94a2930eace831da606ef11f8c13ec5a167300391afb03a31"},
    {32,5,64,32,5,"ea37dba594a205e94a2930eace831da606ef11f8c13ec5a167300391afb03a31"},
  };
  for (const auto &c : cases) {
    const auto source = synthetic(c.w,c.h);
    rs::TexturePreview out;
    EXPECT(rs::texture_preview(source.data(),source.size(),5,c.w,c.h,c.size,std::nullopt,&out));
    EXPECT(out.width == c.pw && out.height == c.ph);
    EXPECT(sha256_hex(out.rgba.data(),out.rgba.size()) == c.hash);
  }
}
}  // namespace
