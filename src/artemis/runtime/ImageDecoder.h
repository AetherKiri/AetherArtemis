#ifndef AETHERARTEMIS_RUNTIME_IMAGE_DECODER_H_
#define AETHERARTEMIS_RUNTIME_IMAGE_DECODER_H_

#include <aether/RgbaAlphaBounds.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace aetherinternal::artemis::runtime {

struct RgbaImage {
  uint32_t width = 0;
  uint32_t height = 0;
  std::vector<uint8_t> pixels;
  // A cropped dynamic surface keeps the coordinate system of its original
  // canvas. Pixels (0, 0) therefore represent (origin_x, origin_y) in layer
  // space. Ordinary decoded images leave these fields at their defaults.
  uint32_t canvas_width = 0;
  uint32_t canvas_height = 0;
  uint32_t origin_x = 0;
  uint32_t origin_y = 0;
  // Decoded Artemis character parts are commonly stored on a full-stage
  // transparent canvas. Keeping their non-zero-alpha rectangle avoids
  // visiting millions of known-transparent texels in the CPU compositor.
  // Generated or externally updated images leave this false and retain the
  // conservative full-surface path.
  bool alpha_bounds_known = false;
  bool alpha_opaque = false;
  // Ordinary decoded images store straight RGBA. Native GPU renderers may
  // publish premultiplied RGB so the compositor can consume it directly
  // without an expensive full-frame unpremultiply pass.
  bool alpha_premultiplied = false;
  uint32_t alpha_left = 0;
  uint32_t alpha_top = 0;
  uint32_t alpha_right = 0;
  uint32_t alpha_bottom = 0;

  bool valid() const {
    return width != 0 && height != 0 &&
           pixels.size() == static_cast<size_t>(width) * height * 4u;
  }

  void AnalyzeAlpha() {
    alpha_bounds_known = false;
    alpha_opaque = false;
    alpha_left = alpha_top = alpha_right = alpha_bottom = 0;
    if (!valid()) return;

    RgbaAlphaBounds bounds;
    for (uint32_t y = 0; y < height; ++y) {
      const uint8_t* row =
          pixels.data() + static_cast<size_t>(y) * width * 4u;
      bounds.AddRow(row, width, y);
    }
    alpha_bounds_known = true;
    alpha_opaque = bounds.opaque;
    alpha_left = bounds.left;
    alpha_top = bounds.top;
    alpha_right = bounds.right;
    alpha_bottom = bounds.bottom;
  }
};

class ImageDecoder {
 public:
  static bool Decode(const uint8_t* data, size_t size,
                     const std::string& path_hint, RgbaImage* output,
                     std::string* error = nullptr);
};

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_IMAGE_DECODER_H_
