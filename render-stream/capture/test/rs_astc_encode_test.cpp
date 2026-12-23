// The astcenc wrapper on synthetic images: exact block bytes, partial edge blocks, mip chains,
// determinism across threads, refusals, and the opacity proof. Decoded pixels are checked with a
// second, independent ASTC decoder (Android's, from the vendored basisu tree). Then the image an
// `astc4096` variant is made of: its size, the resize, its mip chain and the proof in the
// texture's own dimensions, against direct evaluations of their definitions.
//   rs_astc_encode_test          the checks
//   rs_astc_encode_test --bench  print the single-thread encode time per megapixel
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "encoder/3rdparty/android_astc_decomp.h"
#include "rs_astc_encode.h"
#include "rs_astc_reduce.h"
#include "rs_sha256.h"

namespace astc = grc::rs::astc;
using grc::rs::PageBytes;

namespace {

int g_fail = 0;
#define CHECK(cond, ...)                                        \
  do {                                                          \
    if (!(cond)) {                                              \
      std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
      std::fprintf(stderr, __VA_ARGS__);                        \
      std::fprintf(stderr, "\n");                               \
      ++g_fail;                                                 \
    }                                                           \
  } while (0)

struct Image {
  std::uint32_t w = 0, h = 0;
  std::vector<std::uint8_t> px;
  astc::Level level() const { return {w, h, px.data()}; }
};

template <typename F>
Image make(std::uint32_t w, std::uint32_t h, F &&texel) {
  Image im{w, h, std::vector<std::uint8_t>(std::size_t(w) * h * 4)};
  for (std::uint32_t y = 0; y < h; ++y)
    for (std::uint32_t x = 0; x < w; ++x) texel(x, y, &im.px[(std::size_t(y) * w + x) * 4]);
  return im;
}

// A tinted luminance ramp with an alpha disc: fully opaque inside, a soft edge, zero outside.
Image sprite(std::uint32_t w, std::uint32_t h) {
  return make(w, h, [&](std::uint32_t x, std::uint32_t y, std::uint8_t *p) {
    const double t = 0.5 * (double(x) / w + double(y) / h);
    const double r = std::hypot(double(x) / w - 0.5, double(y) / h - 0.5);
    const double a = std::clamp((0.4 - r) / 0.08, 0.0, 1.0);
    p[0] = std::uint8_t(40 + 180 * t);
    p[1] = std::uint8_t(60 + 150 * t);
    p[2] = std::uint8_t(100 + 100 * t);
    p[3] = std::uint8_t(std::lround(a * 255));
  });
}

std::vector<Image> mip_chain(Image base) {
  std::vector<Image> out{std::move(base)};
  while (out.back().w > 1 || out.back().h > 1) {
    const Image &s = out.back();
    out.push_back(make(std::max(1u, s.w / 2), std::max(1u, s.h / 2),
                       [&](std::uint32_t x, std::uint32_t y, std::uint8_t *p) {
                         std::memcpy(p, &s.px[(std::size_t(y) * 2 * s.w + x * 2) * 4], 4);
                       }));
  }
  return out;
}

PageBytes encode(const std::vector<Image> &levels) {
  std::vector<astc::Level> in;
  for (const Image &im : levels) in.push_back(im.level());
  PageBytes out;
  std::string error;
  astc::Codec codec;
  CHECK(codec.encode(in.data(), in.size(), &out, &error), "encode: %s", error.c_str());
  return out;
}

// The independent decoder, clipped to the image.
std::vector<std::uint8_t> decode(const std::uint8_t *blocks, std::uint32_t w, std::uint32_t h) {
  std::vector<std::uint8_t> out(std::size_t(w) * h * 4);
  std::uint8_t texels[64];
  for (std::uint32_t y = 0; y < h; y += 4) {
    for (std::uint32_t x = 0; x < w; x += 4, blocks += 16) {
      CHECK(basisu_astc::astc::decompress_ldr(texels, blocks, false, 4, 4), "bad block at %u,%u", x, y);
      for (std::uint32_t dy = 0; dy < 4 && y + dy < h; ++dy)
        for (std::uint32_t dx = 0; dx < 4 && x + dx < w; ++dx)
          std::memcpy(&out[(std::size_t(y + dy) * w + x + dx) * 4], texels + (dy * 4 + dx) * 4, 4);
    }
  }
  return out;
}

double alpha_weighted_psnr(const Image &im, const std::vector<std::uint8_t> &got) {
  double sum = 0;
  for (std::size_t i = 0; i < im.px.size(); i += 4) {
    for (int c = 0; c < 3; ++c) {
      const double d = (im.px[i + c] * im.px[i + 3] - got[i + c] * got[i + 3]) / 255.0;
      sum += d * d;
    }
    const double a = double(im.px[i + 3]) - got[i + 3];
    sum += a * a;
  }
  return sum == 0 ? 99 : 10 * std::log10(255.0 * 255.0 * double(im.px.size()) / sum);
}

void check_exact_blocks() {
  // A block of one colour is a void-extent block: a fixed header, then RGBA as UNORM16.
  const Image flat = make(5, 3, [](std::uint32_t, std::uint32_t, std::uint8_t *p) {
    p[0] = 0x12, p[1] = 0x34, p[2] = 0x56, p[3] = 0xFE;
  });
  const std::uint8_t block[16] = {0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                  0x12, 0x12, 0x34, 0x34, 0x56, 0x56, 0xFE, 0xFE};
  const PageBytes got = encode({flat});
  CHECK(got.size() == 32, "5x3 is two blocks, got %zu bytes", got.size());
  if (got.size() == 32) {
    CHECK(std::memcmp(got.data(), block, 16) == 0 && std::memcmp(got.data() + 16, block, 16) == 0,
          "flat colour block bytes");
  }
#if defined(__linux__) && defined(__x86_64__)
  // Other platforms may differ: astcenc fills its angular tables with the C library's sinf/cosf.
  const PageBytes ref = encode({sprite(64, 64)});
  const std::string hash = grc::sha256_hex(ref.data(), ref.size());
  CHECK(hash == "95c50beb92f047dcd5121d4c269a96283c2c7321dd0849d21682bd8d642cfb8c", "64x64 sprite blocks changed: %s; a change of bytes needs a new params id",
        hash.c_str());
#endif
}

void check_shapes() {
  const std::uint32_t sizes[][2] = {{1, 1}, {3, 5}, {4, 4}, {7, 2}, {64, 64}, {130, 67}, {257, 1}};
  for (const auto &size : sizes) {
    const auto levels = mip_chain(sprite(size[0], size[1]));
    std::size_t want = 0;
    for (const Image &im : levels) want += std::size_t((im.w + 3) / 4) * ((im.h + 3) / 4) * 16;
    const PageBytes got = encode(levels);
    CHECK(got.size() == want, "%ux%u: %zu bytes, want %zu", size[0], size[1], got.size(), want);
    if (got.size() != want) continue;
    const std::uint8_t *at = got.data();
    astc::Codec codec;
    for (const Image &im : levels) {
      // Each level is encoded on its own: the same bytes as that level alone.
      const PageBytes alone = encode({im});
      const std::size_t n = astc::level_bytes(im.w, im.h);
      CHECK(alone.size() == n && std::memcmp(alone.data(), at, n) == 0, "%ux%u level bytes", im.w, im.h);
      const auto pixels = decode(at, im.w, im.h);
      if (im.w * im.h >= 256) {
        const double psnr = alpha_weighted_psnr(im, pixels);
        CHECK(psnr > 35, "%ux%u: PSNR %.1f dB", im.w, im.h, psnr);
      }
      std::vector<std::uint8_t> own;
      CHECK(codec.decode_rgba8(at, n, im.w, im.h, &own), "own decode");
      int worst = 0;
      for (std::size_t i = 0; i < own.size(); ++i) worst = std::max(worst, std::abs(own[i] - pixels[i]));
      CHECK(worst <= 1, "%ux%u: decoders differ by %d", im.w, im.h, worst);
      at += n;
    }
  }
}

// Class of the 32x32 block and the 4x4-cell mask behind it, from a GOM1 body.
bool cell_opaque(const PageBytes &map, std::uint32_t w, std::uint32_t cx, std::uint32_t cy) {
  if (map[17] != 0) return map[17] == 1;
  const std::size_t bw = (std::size_t(w) + 31) / 32;
  std::uint32_t h = 0;
  std::memcpy(&h, map.data() + 12, 4);
  const std::size_t blocks = bw * ((std::size_t(h) + 31) / 32), want = (cy / 8) * bw + cx / 8;
  std::size_t mask = 18 + (blocks + 3) / 4;
  for (std::size_t i = 0;; ++i) {
    const unsigned cls = (map[18 + i / 4] >> (2 * (i % 4))) & 3;
    if (i == want) {
      return cls == 1 || (cls == 3 && ((map[mask + cy % 8] >> (cx % 8)) & 1));
    }
    if (cls == 3) mask += 8;
  }
}

PageBytes proof(const Image &im) {
  const PageBytes blocks = encode({im});
  astc::Codec codec;
  return codec.opacity(blocks.data(), blocks.size(), im.w, im.h);
}

void check_opacity() {
  const auto ramp = [](std::uint8_t alpha) {
    return make(70, 130, [alpha](std::uint32_t x, std::uint32_t y, std::uint8_t *p) {
      p[0] = std::uint8_t(x * 3), p[1] = std::uint8_t(y), p[2] = 90, p[3] = alpha;
    });
  };
  const auto flat = [](std::uint8_t alpha) {
    return make(70, 130, [alpha](std::uint32_t, std::uint32_t, std::uint8_t *p) {
      p[0] = 200, p[1] = 100, p[2] = 90, p[3] = alpha;
    });
  };
  for (const PageBytes &map : {proof(ramp(255)), proof(flat(255))}) {
    CHECK(map.size() == 18 && map[17] == 1, "alpha 255 is not a whole-opaque proof");
  }
  for (const PageBytes &map : {proof(ramp(0)), proof(flat(0))}) {
    CHECK(map.size() == 18 && map[17] == 2, "alpha 0 is not a whole-transparent proof");
  }
  // One-colour blocks keep alpha exactly, so 254 and 1 stay short of both ends. (Over a colour
  // ramp the encoder can round 254 up to 255. Those texels then are opaque, and the proof, which
  // describes the encoded blocks and not the source, says so.)
  for (const PageBytes &map : {proof(flat(254)), proof(flat(1)), proof(ramp(250))}) {
    CHECK(map.size() > 18 && map[17] == 0, "partial alpha is a whole-image proof");
    CHECK(std::all_of(map.begin() + 18, map.end(), [](std::uint8_t b) { return b == 0; }),
          "partial alpha proves a cell");
  }

  // Mixed alpha: whatever the encoder rounded, a proven cell decodes opaque in both decoders.
  const Image noisy = make(131, 67, [](std::uint32_t x, std::uint32_t y, std::uint8_t *p) {
    p[0] = std::uint8_t(x), p[1] = std::uint8_t(y * 2), p[2] = 30;
    p[3] = x < 64 ? 255 : std::uint8_t(255 - (x * 7 + y * 3) % 3);
  });
  for (const Image &im : {noisy, sprite(131, 67), ramp(254)}) {
    const PageBytes blocks = encode({im});
    const auto pixels = decode(blocks.data(), im.w, im.h);
    astc::Codec codec;
    const PageBytes map = codec.opacity(blocks.data(), blocks.size(), im.w, im.h);
    CHECK(!map.empty(), "no proof");
    if (map.empty()) continue;
    int proven = 0;
    for (std::uint32_t cy = 0; cy * 4 < im.h; ++cy) {
      for (std::uint32_t cx = 0; cx * 4 < im.w; ++cx) {
        if (!cell_opaque(map, im.w, cx, cy)) continue;
        ++proven;
        for (std::uint32_t y = cy * 4; y < std::min(im.h, cy * 4 + 4); ++y)
          for (std::uint32_t x = cx * 4; x < std::min(im.w, cx * 4 + 4); ++x)
            CHECK(pixels[(std::size_t(y) * im.w + x) * 4 + 3] == 255, "proven texel %u,%u is not opaque", x, y);
      }
    }
    CHECK(proven > 0 && proven < int(((im.w + 3) / 4) * ((im.h + 3) / 4)), "%d cells proven", proven);
  }

  astc::Codec codec;
  const PageBytes blocks = encode({ramp(255)});
  CHECK(codec.opacity(blocks.data(), blocks.size() - 16, 70, 130).empty(), "a short body gave a proof");
  CHECK(codec.opacity(blocks.data(), blocks.size(), 74, 130).empty(), "a wrong shape gave a proof");
}

void check_threads() {
  std::vector<std::vector<Image>> inputs;
  for (std::uint32_t i = 0; i < 6; ++i) inputs.push_back(mip_chain(sprite(90 + 13 * i, 70 + 9 * i)));
  std::vector<PageBytes> want;
  for (const auto &in : inputs) want.push_back(encode(in));
  std::vector<std::vector<PageBytes>> got(4);
  std::vector<std::thread> threads;
  for (std::size_t t = 0; t < got.size(); ++t) {
    threads.emplace_back([&, t] {
      for (const auto &in : inputs) got[t].push_back(encode(in));
    });
  }
  for (auto &thread : threads) thread.join();
  for (const auto &list : got) CHECK(list == want, "blocks depend on the thread");

  // One Codec for several images: an earlier call leaves nothing behind.
  astc::Codec codec;
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    std::vector<astc::Level> in;
    for (const Image &im : inputs[i]) in.push_back(im.level());
    PageBytes out;
    std::string error;
    CHECK(codec.encode(in.data(), in.size(), &out, &error) && out == want[i], "reused codec, image %zu", i);
  }
}

void check_refusals() {
  const Image im = sprite(16, 16);
  const auto refuses = [&](std::vector<astc::Level> levels, const char *what) {
    astc::Codec codec;
    PageBytes out(3, 7);
    std::string error;
    CHECK(!codec.encode(levels.data(), levels.size(), &out, &error) && !error.empty() && out.size() == 3,
          "accepted %s", what);
  };
  refuses({}, "no level");
  refuses({{0, 4, im.px.data()}}, "a zero size");
  refuses({{16, 16, nullptr}}, "no pixels");
  refuses({{16, 16, im.px.data()}, {4, 8, im.px.data()}}, "a level of the wrong size");
}

std::uint32_t next_random(std::uint32_t *state) {
  *state = *state * 1664525u + 1013904223u;
  return *state >> 16;
}

Image noise(std::uint32_t w, std::uint32_t h, std::uint32_t seed) {
  return make(w, h, [&seed](std::uint32_t, std::uint32_t, std::uint8_t *p) {
    for (int c = 0; c < 3; ++c) p[c] = std::uint8_t(next_random(&seed));
    // A third transparent, a third opaque, the rest anything.
    const auto a = next_random(&seed);
    p[3] = a % 3 == 0 ? 0 : a % 3 == 1 ? 255 : std::uint8_t(a >> 3);
  });
}

Image resize(const Image &im, std::uint32_t w, std::uint32_t h) {
  Image out{w, h, {}};
  PageBytes px;
  CHECK(astc::area_average(im.px.data(), {im.w, im.h}, {w, h}, &px), "%ux%u to %ux%u refused", im.w, im.h, w, h);
  out.px.assign(px.begin(), px.end());
  return out;
}

// The definition, one destination texel at a time: areas in units of 1/w by 1/h of a source texel.
Image resize_by_definition(const Image &im, std::uint32_t w, std::uint32_t h) {
  return make(w, h, [&](std::uint32_t dx, std::uint32_t dy, std::uint8_t *p) {
    std::uint64_t plain[3] = {}, weighted[3] = {}, alpha = 0, area = 0;
    for (std::uint64_t y = 0; y < im.h; ++y) {
      const auto y0 = std::max<std::uint64_t>(y * h, std::uint64_t(dy) * im.h);
      const auto y1 = std::min<std::uint64_t>((y + 1) * h, std::uint64_t(dy + 1) * im.h);
      if (y0 >= y1) continue;
      for (std::uint64_t x = 0; x < im.w; ++x) {
        const auto x0 = std::max<std::uint64_t>(x * w, std::uint64_t(dx) * im.w);
        const auto x1 = std::min<std::uint64_t>((x + 1) * w, std::uint64_t(dx + 1) * im.w);
        if (x0 >= x1) continue;
        const std::uint64_t part = (x1 - x0) * (y1 - y0);
        const std::uint8_t *q = &im.px[(y * im.w + x) * 4];
        for (int c = 0; c < 3; ++c) plain[c] += part * q[c], weighted[c] += part * q[3] * q[c];
        alpha += part * q[3];
        area += part;
      }
    }
    CHECK(area == std::uint64_t(im.w) * im.h, "a texel covers the wrong area");
    const auto half_up = [](std::uint64_t sum, std::uint64_t over) {
      return std::uint8_t(sum / over + (2 * (sum % over) >= over ? 1 : 0));
    };
    for (int c = 0; c < 3; ++c) p[c] = alpha == 0 ? half_up(plain[c], area) : half_up(weighted[c], alpha);
    p[3] = half_up(alpha, area);
  });
}

void check_reduced_sizes() {
  std::FILE *file = std::fopen(GRC_GOLDEN24_DIR "/astc4096-sizes.txt", "r");
  CHECK(file != nullptr, "no size table");
  if (file == nullptr) return;
  char line[128];
  int rows = 0;
  while (std::fgets(line, sizeof line, file) != nullptr) {
    unsigned w = 0, h = 0, rw = 0, rh = 0;
    if (line[0] == '#' || std::sscanf(line, "%u %u %u %u", &w, &h, &rw, &rh) != 4) continue;
    const auto got = astc::reduced_size(w, h);
    CHECK(got.width == rw && got.height == rh, "%ux%u reduces to %ux%u, want %ux%u", w, h, got.width, got.height, rw, rh);
    ++rows;
  }
  std::fclose(file);
  CHECK(rows == 27, "%d rows in the size table", rows);
}

void check_resize() {
  const auto flat = [](std::uint32_t w, std::uint32_t h, std::uint8_t a) {
    return make(w, h, [a](std::uint32_t, std::uint32_t, std::uint8_t *p) { p[0] = 12, p[1] = 201, p[2] = 77, p[3] = a; });
  };
  for (const int a : {0, 1, 128, 254, 255}) {
    const Image out = resize(flat(5380, 7, std::uint8_t(a)), 4096, 5);
    CHECK(out.px == flat(4096, 5, std::uint8_t(a)).px, "a constant image changed at alpha %d", a);
  }

  // Half size: plain averages, halves up.
  const Image pairs = make(4, 2, [](std::uint32_t x, std::uint32_t y, std::uint8_t *p) {
    const std::uint8_t v[2][4] = {{0, 1, 10, 20}, {0, 1, 30, 41}};
    p[0] = v[y][x], p[1] = 5, p[2] = 255, p[3] = 255;
  });
  const Image halved = resize(pairs, 2, 1);
  CHECK(halved.px == (std::vector<std::uint8_t>{1, 5, 255, 255, 25, 5, 255, 255}), "2:1 averages");

  // No bleed: hidden red takes no part in the colour, and alpha is a plain average.
  const Image edge = make(4, 1, [](std::uint32_t x, std::uint32_t, std::uint8_t *p) {
    const bool clear = x == 0 || x == 3;
    p[0] = clear ? 255 : 0, p[1] = 0, p[2] = clear ? 0 : 200, p[3] = clear ? 0 : 255;
  });
  CHECK(resize(edge, 2, 1).px == (std::vector<std::uint8_t>{0, 0, 200, 128, 0, 0, 200, 128}), "transparent red bled");
  // 3:2 at an edge: texel 0 is all of source 0 and half of source 1.
  const Image third = make(3, 1, [](std::uint32_t x, std::uint32_t, std::uint8_t *p) {
    p[0] = x == 0 ? 30 : 90, p[1] = p[2] = 0, p[3] = 255;
  });
  CHECK(resize(third, 2, 1).px == (std::vector<std::uint8_t>{50, 0, 0, 255, 90, 0, 0, 255}), "3:2 coverage");
  // Nothing visible: the hidden colour is the plain average.
  const Image hidden = make(2, 1, [](std::uint32_t x, std::uint32_t, std::uint8_t *p) {
    p[0] = x ? 100 : 40, p[1] = 9, p[2] = 0, p[3] = 0;
  });
  CHECK(resize(hidden, 1, 1).px == (std::vector<std::uint8_t>{70, 9, 0, 0}), "a transparent average");

  const std::uint32_t sizes[][4] = {{13, 7, 5, 3},     {17, 17, 16, 16}, {9, 4, 9, 3},   {40, 1, 13, 1},
                                    {1, 31, 1, 7},     {5, 5, 5, 5},     {64, 48, 1, 1}, {4101, 5, 4096, 5},
                                    {1, 5000, 1, 4096}, {8193, 1, 4096, 1}};
  for (const auto &z : sizes) {
    const Image im = noise(z[0], z[1], z[0] * 31 + z[1]);
    CHECK(resize(im, z[2], z[3]).px == resize_by_definition(im, z[2], z[3]).px, "%ux%u to %ux%u differs from its definition",
          z[0], z[1], z[2], z[3]);
  }
  PageBytes out;
  CHECK(!astc::area_average(edge.px.data(), {4, 1}, {5, 1}, &out) && !astc::area_average(edge.px.data(), {4, 1}, {0, 1}, &out) &&
            !astc::area_average(nullptr, {4, 1}, {2, 1}, &out) && !astc::area_average(edge.px.data(), {65536, 1}, {2, 1}, &out),
        "an impossible resize was accepted");

  // The chain: every level from the one before it, down to 1x1.
  const Image wide = noise(5000, 11, 3);
  std::vector<PageBytes> levels;
  CHECK(astc::reduced_levels(wide.px.data(), {5000, 11}, false, &levels) && levels.size() == 1, "one level without mipmaps");
  CHECK(astc::reduced_levels(wide.px.data(), {5000, 11}, true, &levels) && levels.size() == 13, "%zu levels", levels.size());
  Image want = resize_by_definition(wide, 4096, 9);
  for (std::size_t i = 0; i < levels.size(); ++i) {
    if (i != 0) want = resize_by_definition(want, std::max(1u, want.w / 2), std::max(1u, want.h / 2));
    CHECK(std::vector<std::uint8_t>(levels[i].begin(), levels[i].end()) == want.px, "level %zu", i);
  }
  // Integer arithmetic only, so these bytes are the same on every platform.
  std::string all;
  for (const PageBytes &level : levels) all.append(level.begin(), level.end());
  const std::string hash = grc::sha256_hex(reinterpret_cast<const std::uint8_t *>(all.data()), all.size());
  CHECK(hash == "a77892354d7ff525171c0f3ba104da1d150d6fdf873b113e086bbe8d822d1363", "the reduced image's bytes changed: %s; a change of bytes needs a new params id", hash.c_str());
}

// Whether a GOM1 of any cell size proves the texel (x, y) opaque.
bool texel_proven(const PageBytes &map, std::uint32_t w, std::uint32_t h, std::uint32_t x, std::uint32_t y) {
  if (map[17] != 0) return map[17] == 1;
  const std::uint32_t side = 32u >> map[16];
  const std::size_t bw = (std::size_t(w) + 31) / 32, blocks = bw * ((std::size_t(h) + 31) / 32);
  const std::size_t want = (y / 32) * bw + x / 32;
  const auto cls = [&](std::size_t i) { return (map[18 + i / 4] >> (2 * (i % 4))) & 3; };
  if (cls(want) != 3) return cls(want) == 1;
  std::size_t mask = 18 + (blocks + 3) / 4;
  for (std::size_t i = 0; i < want; ++i) mask += cls(i) == 3 ? side * side / 8 : 0;
  const std::uint32_t bit = ((y % 32) >> map[16]) * side + ((x % 32) >> map[16]);
  return ((map[mask + bit / 8] >> (bit % 8)) & 1) != 0;
}

void check_reduced_opacity() {
  // Against the definition: a cell is proven when no reduced texel under it, or beside one, is short of
  // opaque. The reduced images here are arbitrary, so each size meets many alignments.
  const std::uint32_t sizes[][4] = {{53, 21, 40, 16}, {64, 64, 32, 32}, {97, 3, 41, 1}, {33, 70, 33, 69}, {7, 130, 1, 31},
                                    {40, 40, 7, 9}};
  for (const auto &z : sizes) {
    const std::uint32_t W = z[0], H = z[1], w = z[2], h = z[3];
    for (std::uint32_t round = 0; round < 12; ++round) {
      std::uint32_t seed = round * 77 + W;
      PageBytes alpha(std::size_t(w) * h, 255);
      const std::uint32_t holes = round == 0 ? 0 : 1 + (round * w * h) / 300;
      for (std::uint32_t i = 0; i < holes; ++i) alpha[next_random(&seed) % alpha.size()] = round % 2 ? 1 : 0;
      const PageBytes map = astc::reduced_opacity(alpha, {w, h}, {W, H});
      CHECK(map.size() >= 18 && map[16] == 2, "no proof of 4-texel cells");
      if (map.size() < 18) continue;
      std::uint32_t gw = 0, gh = 0;
      std::memcpy(&gw, map.data() + 8, 4), std::memcpy(&gh, map.data() + 12, 4);
      CHECK(gw == W && gh == H, "the proof is %ux%u", gw, gh);
      const auto touches = [](std::uint64_t texel, std::uint64_t from, std::uint64_t to, std::uint64_t small, std::uint64_t whole) {
        for (std::int64_t t = std::int64_t(texel) - 1; t <= std::int64_t(texel) + 1; ++t) {
          if (t < 0 || t >= std::int64_t(small)) continue;
          if (std::uint64_t(t) * whole < to * small && std::uint64_t(t + 1) * whole > from * small) return true;
        }
        return false;
      };
      for (std::uint32_t y = 0; y < H; y += 4) {
        for (std::uint32_t x = 0; x < W; x += 4) {
          bool opaque = true;
          for (std::uint32_t ry = 0; ry < h && opaque; ++ry) {
            if (!touches(ry, y, std::min(y + 4, H), h, H)) continue;
            for (std::uint32_t rx = 0; rx < w && opaque; ++rx)
              if (alpha[std::size_t(ry) * w + rx] != 255 && touches(rx, x, std::min(x + 4, W), w, W)) opaque = false;
          }
          CHECK(texel_proven(map, W, H, x, y) == opaque, "%ux%u over %ux%u: cell at %u,%u", W, H, w, h, x, y);
        }
      }
    }
  }
  CHECK(astc::reduced_opacity(PageBytes(16, 0), {4, 4}, {9, 9}).at(17) == 2, "a clear image is not whole-transparent");
  CHECK(astc::reduced_opacity(PageBytes(15, 0), {4, 4}, {9, 9}).empty() && astc::reduced_opacity(PageBytes(16, 0), {4, 4}, {3, 9}).empty(),
        "a wrong shape gave a proof");

  // Through the encoder: sample the texture's proven texels densely, as a bilinear lookup in the reduced
  // image reads them, with the independent decoder.
  const Image source = make(5000, 24, [](std::uint32_t x, std::uint32_t y, std::uint8_t *p) {
    p[0] = std::uint8_t(x), p[1] = std::uint8_t(y * 9), p[2] = 40;
    p[3] = x % 700 < 300 ? 255 : x % 700 < 500 ? std::uint8_t(x * 7) : 0;
  });
  const auto size = astc::reduced_size(5000, 24);
  std::vector<PageBytes> levels;
  CHECK(astc::reduced_levels(source.px.data(), {5000, 24}, false, &levels), "reduce");
  const PageBytes blocks = encode({{size.width, size.height, std::vector<std::uint8_t>(levels[0].begin(), levels[0].end())}});
  const auto pixels = decode(blocks.data(), size.width, size.height);
  astc::Codec codec;
  const PageBytes map = codec.reduced_opacity(blocks.data(), blocks.size(), size, {5000, 24});
  CHECK(map.size() > 18, "no mixed proof");
  if (map.size() <= 18) return;
  int proven = 0, wrong = 0;
  for (std::uint32_t y = 0; y < 24; ++y) {
    for (std::uint32_t x = 0; x < 5000; ++x) {
      if (!texel_proven(map, 5000, 24, x, y)) continue;
      ++proven;
      for (const double fx : {0.0, 0.5, 0.999}) for (const double fy : {0.0, 0.5, 0.999}) {
        const int u = int(std::floor((x + fx) * size.width / 5000 - 0.5)), v = int(std::floor((y + fy) * size.height / 24 - 0.5));
        for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
          const int rx = std::clamp(u + dx, 0, int(size.width) - 1), ry = std::clamp(v + dy, 0, int(size.height) - 1);
          wrong += pixels[(std::size_t(ry) * size.width + rx) * 4 + 3] != 255;
        }
      }
    }
  }
  CHECK(wrong == 0, "%d samples of proven texels are not opaque", wrong);
  // 300 of each 700 columns are opaque. The margins and the encoder's blocks cost a few at each edge.
  CHECK(proven > 24 * 5000 * 3 / 7 * 9 / 10, "only %d texels proven", proven);
  CHECK(codec.reduced_opacity(blocks.data(), blocks.size() - 16, size, {5000, 24}).empty(), "a short body gave a proof");
}

void bench_reduce() {
  const Image im = noise(5380, 1320, 1);
  for (int i = 0; i < 5; ++i) {
    std::vector<PageBytes> levels;
    const auto t0 = std::chrono::steady_clock::now();
    astc::reduced_levels(im.px.data(), {im.w, im.h}, i % 2 != 0, &levels);
    const auto t1 = std::chrono::steady_clock::now();
    std::printf("reduce 5380x1320, %zu levels: %.1f ms\n", levels.size(),
                std::chrono::duration<double, std::milli>(t1 - t0).count());
  }
}

void bench() {
  bench_reduce();
  const Image im = sprite(2048, 2048);
  for (int i = 0; i < 3; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    const PageBytes blocks = encode({im});
    const auto t1 = std::chrono::steady_clock::now();
    astc::Codec codec;
    const PageBytes map = codec.opacity(blocks.data(), blocks.size(), im.w, im.h);
    const auto t2 = std::chrono::steady_clock::now();
    const double mpx = double(im.w) * im.h / 1e6;
    std::printf("encode %.1f ms/Mpx, opacity %.1f ms/Mpx\n",
                std::chrono::duration<double, std::milli>(t1 - t0).count() / mpx,
                std::chrono::duration<double, std::milli>(t2 - t1).count() / mpx);
  }
}

}  // namespace

int main(int argc, char **argv) {
  if (argc > 1 && std::string(argv[1]) == "--bench") {
    bench();
    return 0;
  }
  CHECK(std::string(astc::kParamsId).rfind(std::string(astc::kEncoderName) + "/", 0) == 0, "params prefix");
  check_exact_blocks();
  check_shapes();
  check_opacity();
  check_threads();
  check_refusals();
  check_reduced_sizes();
  check_resize();
  check_reduced_opacity();
  CHECK(astc::kReducedParamsId == std::string(astc::kParamsId) + "/max4096", "reduced params");
  if (g_fail == 0) std::printf("rs_astc_encode_test: ok\n");
  return g_fail == 0 ? 0 : 1;
}
