#ifndef AETHERARTEMIS_PROVIDER_ARTEMIS_FRAME_OUTPUT_H_
#define AETHERARTEMIS_PROVIDER_ARTEMIS_FRAME_OUTPUT_H_

#include <cstdint>
#include <string_view>

namespace aetherinternal::artemis::provider {

enum class ArtemisFrameOutputMode {
  kSurface,
  kRawSource,
};

struct ArtemisFrameOutputGeometry {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t stride_bytes = 0;
};

inline bool ParseArtemisFrameOutputMode(
    std::string_view value, ArtemisFrameOutputMode* output) {
  if (output == nullptr) return false;
  if (value == "surface") {
    *output = ArtemisFrameOutputMode::kSurface;
    return true;
  }
  if (value == "raw_source") {
    *output = ArtemisFrameOutputMode::kRawSource;
    return true;
  }
  return false;
}

inline const char* ArtemisFrameOutputModeName(ArtemisFrameOutputMode mode) {
  return mode == ArtemisFrameOutputMode::kRawSource ? "raw_source" : "surface";
}

inline ArtemisFrameOutputGeometry SelectArtemisFrameOutputGeometry(
    ArtemisFrameOutputMode mode, uint32_t logical_width,
    uint32_t logical_height, uint32_t surface_width,
    uint32_t surface_height) {
  const bool raw_source = mode == ArtemisFrameOutputMode::kRawSource;
  const uint32_t width = raw_source ? logical_width : surface_width;
  const uint32_t height = raw_source ? logical_height : surface_height;
  return {width, height, width * 4u};
}

}  // namespace aetherinternal::artemis::provider

#endif  // AETHERARTEMIS_PROVIDER_ARTEMIS_FRAME_OUTPUT_H_
