#ifndef AETHERARTEMIS_RUNTIME_RGBA_ALPHA_BOUNDS_H_
#define AETHERARTEMIS_RUNTIME_RGBA_ALPHA_BOUNDS_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace aetherinternal::artemis::runtime {

// Feed top-down RGBA rows. Only the two outermost visible pixels affect
// a row's bounds. Interior holes matter solely to the whole-image opacity.
struct RgbaAlphaBounds {
  uint32_t left = 0, top = 0, right = 0, bottom = 0;
  bool opaque = true;

  void AddRow(const uint8_t* row, uint32_t width, uint32_t y) {
    const auto pixel = [row](uint32_t x) {
      return row + static_cast<size_t>(x) * 4u;
    };
    uint32_t first = 0;
    uint32_t end = width;
#if defined(__aarch64__) && defined(__ARM_NEON)
    while (end - first >= 16 && vmaxvq_u8(vld4q_u8(pixel(first)).val[3]) == 0)
      first += 16;
    while (end - first >= 16 && vmaxvq_u8(vld4q_u8(pixel(end - 16)).val[3]) == 0)
      end -= 16;
#endif
    while (first < end && pixel(first)[3] == 0) ++first;
    while (first < end && pixel(end - 1)[3] == 0) --end;
    if (first != 0 || end != width || first == end) opaque = false;
    if (first == end) return;

    if (bottom == 0) {
      left = first;
      top = y;
    } else {
      left = std::min(left, first);
    }
    right = std::max(right, end);
    bottom = y + 1;
    if (!opaque) return;
    uint32_t x = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    for (; width - x >= 16; x += 16) {
      if (vminvq_u8(vld4q_u8(pixel(x)).val[3]) != 255) {
        opaque = false;
        return;
      }
    }
#endif
    for (; x < width; ++x) {
      if (pixel(x)[3] != 255) {
        opaque = false;
        return;
      }
    }
  }
};

}  // namespace aetherinternal::artemis::runtime
#endif  // AETHERARTEMIS_RUNTIME_RGBA_ALPHA_BOUNDS_H_
