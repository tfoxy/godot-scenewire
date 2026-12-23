#include "rs_astc_encode.h"

#include <algorithm>
#include <exception>
#include <utility>

#include "astcenc.h"
#include "rs_opacity.h"

namespace grc::rs::astc {

namespace {
constexpr astcenc_swizzle kRgba{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
constexpr std::uint16_t kHalfOne = 0x3C00;
// The opacity decode works in bands of this many rows, so it never holds a whole half-float image.
constexpr std::uint32_t kBandRows = 64;

struct Config {
  astcenc_config value;
  astcenc_error status;
};

// Built once per process: astcenc_config_init() writes a static of its own, so it must not run on
// two threads at a time.
const Config &shared_config() {
  static const Config config = [] {
    Config c;
    c.status = astcenc_config_init(ASTCENC_PRF_LDR, 4, 4, 1, ASTCENC_PRE_FASTEST, 0, &c.value);
    return c;
  }();
  return config;
}
}  // namespace

struct Codec::Context {
  astcenc_context *handle = nullptr;
  ~Context() {
    if (handle != nullptr) astcenc_context_free(handle);
  }
};

Codec::Codec() = default;
Codec::~Codec() = default;

bool Codec::ready(std::string *error) {
  if (context_) return true;
  auto context = std::make_unique<Context>();
  const Config &config = shared_config();
  astcenc_error status = config.status;
  if (status == ASTCENC_SUCCESS) status = astcenc_context_alloc(&config.value, 1, &context->handle);
  if (status != ASTCENC_SUCCESS) {
    if (error != nullptr) *error = std::string("astcenc context: ") + astcenc_get_error_string(status);
    return false;
  }
  context_ = std::move(context);
  return true;
}

bool Codec::encode(const Level *levels, std::size_t count, PageBytes *out, std::string *error) {
  if (levels == nullptr || count < 1 || count > 32) {
    *error = "level count must be 1..32";
    return false;
  }
  std::size_t total = 0;
  for (std::size_t i = 0; i < count; ++i) {
    const std::uint32_t w = std::max<std::uint32_t>(1, levels[0].width >> i);
    const std::uint32_t h = std::max<std::uint32_t>(1, levels[0].height >> i);
    if (levels[0].width == 0 || levels[0].height == 0 || levels[i].width != w || levels[i].height != h) {
      *error = "level " + std::to_string(i) + " is not max(1, base >> level) in each dimension";
      return false;
    }
    if (levels[i].rgba == nullptr) {
      *error = "level " + std::to_string(i) + " has no pixels";
      return false;
    }
    total += level_bytes(w, h);
  }
  const std::size_t before = out->size();
  try {
    if (!ready(error)) return false;
    out->resize(before + total);
    std::size_t at = before;
    for (std::size_t i = 0; i < count; ++i) {
      const std::size_t size = level_bytes(levels[i].width, levels[i].height);
      // astcenc's image is mutable because decoding shares the type; encoding only reads it.
      void *plane = const_cast<std::uint8_t *>(levels[i].rgba);
      astcenc_image image{levels[i].width, levels[i].height, 1, ASTCENC_TYPE_U8, &plane};
      const astcenc_error status =
          astcenc_compress_image(context_->handle, &image, &kRgba, out->data() + at, size, 0);
      if (status != ASTCENC_SUCCESS) {
        *error = std::string("astcenc: ") + astcenc_get_error_string(status);
        out->resize(before);
        return false;
      }
      at += size;
    }
    return true;
  } catch (const std::exception &e) {
    *error = std::string("astcenc threw: ") + e.what();
    out->resize(before);
    return false;
  }
}

bool Codec::decode_rgba8(const std::uint8_t *blocks, std::size_t size, std::uint32_t width,
                         std::uint32_t height, std::vector<std::uint8_t> *rgba) {
  if (blocks == nullptr || width == 0 || height == 0 || size != level_bytes(width, height)) return false;
  try {
    if (!ready(nullptr)) return false;
    rgba->assign(static_cast<std::size_t>(width) * height * 4, 0);
    void *plane = rgba->data();
    astcenc_image image{width, height, 1, ASTCENC_TYPE_U8, &plane};
    return astcenc_decompress_image(context_->handle, blocks, size, &image, &kRgba, 0) == ASTCENC_SUCCESS;
  } catch (const std::exception &) {
    return false;
  }
}

PageBytes Codec::alpha_classes(const std::uint8_t *blocks, std::size_t size, std::uint32_t width,
                               std::uint32_t height) {
  if (blocks == nullptr || width == 0 || height == 0 || size != level_bytes(width, height)) return {};
  try {
    if (!ready(nullptr)) return {};
    PageBytes alpha(static_cast<std::size_t>(width) * height);
    std::vector<std::uint16_t> band(static_cast<std::size_t>(width) * std::min(kBandRows, height) * 4);
    for (std::uint32_t y = 0; y < height; y += kBandRows) {
      const std::uint32_t rows = std::min(kBandRows, height - y);
      void *plane = band.data();
      astcenc_image image{width, rows, 1, ASTCENC_TYPE_F16, &plane};
      if (astcenc_decompress_image(context_->handle, blocks + level_bytes(width, y),
                                   level_bytes(width, rows), &image, &kRgba, 0) != ASTCENC_SUCCESS) {
        return {};
      }
      std::uint8_t *row = alpha.data() + static_cast<std::size_t>(y) * width;
      for (std::size_t i = 0; i < static_cast<std::size_t>(width) * rows; ++i) {
        const std::uint16_t a = band[i * 4 + 3];
        row[i] = a == kHalfOne ? 255 : a == 0 ? 0 : 1;
      }
    }
    return alpha;
  } catch (const std::exception &) {
    return {};
  }
}

PageBytes Codec::opacity(const std::uint8_t *blocks, std::size_t size, std::uint32_t width,
                         std::uint32_t height) {
  try {
    const PageBytes alpha = alpha_classes(blocks, size, width, height);
    return encode_opacity<PageBytes>(width, height, alpha.data(), alpha.size(), 1, 0);
  } catch (const std::exception &) {
    return {};
  }
}

PageBytes Codec::reduced_opacity(const std::uint8_t *blocks, std::size_t size, Size reduced, Size full) {
  try {
    return astc::reduced_opacity(alpha_classes(blocks, size, reduced.width, reduced.height), reduced, full);
  } catch (const std::exception &) {
    return {};
  }
}

}  // namespace grc::rs::astc
