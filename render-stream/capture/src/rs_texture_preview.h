// Loading-preview reductions read level-zero texels in stored colour space. They run only on
// settled, immutable bytes, outside the texture publication path.
#ifndef GRC_RS_TEXTURE_PREVIEW_H
#define GRC_RS_TEXTURE_PREVIEW_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "rs2_snapshot.h"

namespace grc::rs {

struct TexturePreview {
  std::uint32_t width = 0, height = 0;
  std::vector<std::uint8_t> rgba;
};

// Whether the reduction has a reader for this Godot Image::Format value.
bool texture_preview_format_supported(std::int64_t format);

// Order the source endpoints, round outwards, then intersect with logical texture bounds.
// Empty or non-finite rectangles have no key; a null region otherwise denotes a page preview.
rs2::PreviewRegion preview_region_key(double x, double y, double w, double h,
                                     std::uint32_t logical_width, std::uint32_t logical_height);

// Map a logical key outwards onto physical level zero. A page stays the whole image.
rs2::PreviewRegion preview_physical_region(rs2::PreviewRegion logical, std::uint32_t logical_width,
    std::uint32_t logical_height, std::uint32_t physical_width, std::uint32_t physical_height);

// How many leading bytes of level zero texture_preview() reads for `region`: up to the last texel of
// the box's last row. 0 for arguments it refuses.
std::uint64_t texture_preview_extent(std::int64_t format, std::uint32_t width, std::uint32_t height,
                                     rs2::PreviewRegion region);

// `pixels` starts at level zero, without the GRT1 header. Formats are Godot Image::Format ints:
// L8, LA8, R8, RG8, RGB8, RGBA8, RGBH and RGBAH. `region`, when set, is an integer physical
// texel box inside this image. False for an unsupported format, invalid box or truncated input.
// `bytes` is the size of the level data; of it, only texture_preview_extent() bytes are read.
// The output dimensions use ties-to-even aspect rounding; source box boundaries round ties up.
// Each cell stores alpha-weighted straight RGB and sqrt(coverage) alpha, quantized ties-to-even.
bool texture_preview(const std::uint8_t *pixels, std::size_t bytes, std::int64_t format,
                     std::uint32_t width, std::uint32_t height, std::uint32_t size,
                     rs2::PreviewRegion region, TexturePreview *out);

}  // namespace grc::rs

#endif  // GRC_RS_TEXTURE_PREVIEW_H
