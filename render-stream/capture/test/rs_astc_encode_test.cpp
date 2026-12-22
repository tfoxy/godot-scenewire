// The astcenc wrapper on synthetic images: exact block bytes, partial edge blocks, mip chains,
// determinism across threads, refusals, and the opacity proof. Decoded pixels are checked with a
// second, independent ASTC decoder (Android's, from the vendored basisu tree).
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

void bench() {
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
  if (g_fail == 0) std::printf("rs_astc_encode_test: ok\n");
  return g_fail == 0 ? 0 : 1;
}
