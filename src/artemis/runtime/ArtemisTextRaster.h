#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_TEXT_RASTER_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_TEXT_RASTER_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace aetherinternal::artemis::runtime::text_raster {

struct CoverageMask {
  uint32_t width = 0;
  uint32_t height = 0;
  std::vector<uint8_t> pixels;

  uint8_t At(uint32_t x, uint32_t y) const {
    if (x >= width || y >= height) return 0;
    return pixels[static_cast<size_t>(y) * width + x];
  }
};

// CFontRenderer grows the grayscale glyph bitmap with a square maximum
// filter. The returned mask includes `radius` pixels of padding on every side.
inline CoverageMask GrowNativeOutlineCoverage(
    const std::vector<uint8_t>& source, uint32_t width, uint32_t height,
    uint32_t radius) {
  CoverageMask result;
  result.width = width + radius * 2u;
  result.height = height + radius * 2u;
  result.pixels.assign(
      static_cast<size_t>(result.width) * result.height, 0);
  if (source.size() < static_cast<size_t>(width) * height) return result;

  for (uint32_t output_y = 0; output_y < result.height; ++output_y) {
    for (uint32_t output_x = 0; output_x < result.width; ++output_x) {
      const int source_x = static_cast<int>(output_x) -
                           static_cast<int>(radius);
      const int source_y = static_cast<int>(output_y) -
                           static_cast<int>(radius);
      uint8_t maximum = 0;
      for (int sample_y = source_y - static_cast<int>(radius);
           sample_y <= source_y + static_cast<int>(radius); ++sample_y) {
        if (sample_y < 0 || sample_y >= static_cast<int>(height)) continue;
        for (int sample_x = source_x - static_cast<int>(radius);
             sample_x <= source_x + static_cast<int>(radius); ++sample_x) {
          if (sample_x < 0 || sample_x >= static_cast<int>(width)) continue;
          maximum = std::max(
              maximum,
              source[static_cast<size_t>(sample_y) * width +
                     static_cast<size_t>(sample_x)]);
        }
      }
      result.pixels[static_cast<size_t>(output_y) * result.width + output_x] =
          maximum;
    }
  }
  return result;
}

struct OutlinedPixel {
  uint32_t color = 0;
  uint8_t coverage = 0;
};

inline OutlinedPixel ComposeNativeOutlinedPixel(
    uint8_t foreground_coverage, uint8_t outline_coverage,
    uint32_t foreground_color, uint32_t outline_color) {
  if (foreground_coverage == 0) {
    return {outline_color, outline_coverage};
  }
  const auto mix_channel = [&](uint32_t shift) {
    const uint8_t foreground =
        static_cast<uint8_t>(foreground_color >> shift);
    const uint8_t background = static_cast<uint8_t>(outline_color >> shift);
    return static_cast<uint8_t>(
        (static_cast<uint32_t>(foreground) * foreground_coverage +
         static_cast<uint32_t>(background) * (255u - foreground_coverage) +
         127u) /
        255u);
  };
  return {
      0xff000000u |
          (static_cast<uint32_t>(mix_channel(16u)) << 16u) |
          (static_cast<uint32_t>(mix_channel(8u)) << 8u) |
          static_cast<uint32_t>(mix_channel(0u)),
      255u};
}

}  // namespace aetherinternal::artemis::runtime::text_raster

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_TEXT_RASTER_H_
