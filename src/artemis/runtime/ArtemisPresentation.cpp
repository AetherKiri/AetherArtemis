#include "ArtemisPresentation.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace aetherinternal::artemis::runtime {
namespace {

struct AxisSample {
  uint32_t first = 0;
  uint32_t second = 0;
  uint32_t fraction = 0;
};

std::vector<AxisSample> BuildAxisSamples(uint32_t source_size,
                                        uint32_t destination_size) {
  std::vector<AxisSample> samples(destination_size);
  for (uint32_t destination = 0; destination < destination_size;
       ++destination) {
    const double source = std::clamp(
        (static_cast<double>(destination) + 0.5) * source_size /
                destination_size -
            0.5,
        0.0, static_cast<double>(source_size - 1u));
    const double base = std::floor(source);
    AxisSample& sample = samples[destination];
    sample.first = static_cast<uint32_t>(base);
    sample.second = std::min(sample.first + 1u, source_size - 1u);
    sample.fraction = static_cast<uint32_t>(std::clamp(
        std::llround((source - base) * 65536.0), 0ll, 65536ll));
  }
  return samples;
}

uint8_t Interpolate(uint8_t top_left, uint8_t top_right,
                    uint8_t bottom_left, uint8_t bottom_right,
                    uint32_t x_fraction, uint32_t y_fraction) {
  constexpr uint64_t kOne = 65536u;
  const uint64_t top = static_cast<uint64_t>(top_left) *
                           (kOne - x_fraction) +
                       static_cast<uint64_t>(top_right) * x_fraction;
  const uint64_t bottom = static_cast<uint64_t>(bottom_left) *
                              (kOne - x_fraction) +
                          static_cast<uint64_t>(bottom_right) * x_fraction;
  return static_cast<uint8_t>(
      (top * (kOne - y_fraction) + bottom * y_fraction + (1ull << 31u)) >>
      32u);
}

}  // namespace

ArtemisGpuPresentationAlphaMode SelectArtemisGpuPresentationAlphaMode(
    uint32_t target_clear_argb) {
  return (target_clear_argb >> 24u) == 0xffu
             ? ArtemisGpuPresentationAlphaMode::kPreserveDestination
             : ArtemisGpuPresentationAlphaMode::kAccumulateDestination;
}

ArtemisPresentationViewport ComputeArtemisPresentationViewport(
    uint32_t logical_width, uint32_t logical_height, uint32_t surface_width,
    uint32_t surface_height) {
  ArtemisPresentationViewport viewport;
  if (logical_width == 0 || logical_height == 0 || surface_width == 0 ||
      surface_height == 0) {
    return viewport;
  }

  const uint64_t logical_aspect =
      static_cast<uint64_t>(logical_width) * surface_height;
  const uint64_t surface_aspect =
      static_cast<uint64_t>(surface_width) * logical_height;
  if (logical_aspect > surface_aspect) {
    viewport.width = surface_width;
    viewport.height = std::max<uint32_t>(
        1u, static_cast<uint32_t>(
                static_cast<uint64_t>(surface_width) * logical_height /
                logical_width));
  } else if (logical_aspect < surface_aspect) {
    viewport.height = surface_height;
    viewport.width = std::max<uint32_t>(
        1u, static_cast<uint32_t>(
                static_cast<uint64_t>(surface_height) * logical_width /
                logical_height));
  } else {
    viewport.width = surface_width;
    viewport.height = surface_height;
  }
  viewport.left = (surface_width - viewport.width) / 2u;
  viewport.top = (surface_height - viewport.height) / 2u;
  return viewport;
}

bool BuildArtemisPresentationFrame(
    const std::vector<uint8_t>& logical_frame, uint32_t logical_width,
    uint32_t logical_height, uint32_t surface_width, uint32_t surface_height,
    std::vector<uint8_t>* surface_frame) {
  if (surface_frame == nullptr || logical_width == 0 || logical_height == 0 ||
      surface_width == 0 || surface_height == 0 ||
      logical_frame.size() !=
          static_cast<size_t>(logical_width) * logical_height * 4u ||
      static_cast<uint64_t>(surface_width) * surface_height * 4u >
          std::numeric_limits<size_t>::max()) {
    return false;
  }

  const ArtemisPresentationViewport viewport =
      ComputeArtemisPresentationViewport(logical_width, logical_height,
                                         surface_width, surface_height);
  if (viewport.width == 0 || viewport.height == 0) return false;

  surface_frame->assign(
      static_cast<size_t>(surface_width) * surface_height * 4u, 0u);
  for (size_t alpha = 3u; alpha < surface_frame->size(); alpha += 4u) {
    (*surface_frame)[alpha] = 255u;
  }

  if (logical_width == viewport.width &&
      logical_height == viewport.height) {
    for (uint32_t y = 0; y < logical_height; ++y) {
      const size_t source_offset =
          static_cast<size_t>(y) * logical_width * 4u;
      const size_t destination_offset =
          (static_cast<size_t>(viewport.top + y) * surface_width +
           viewport.left) *
          4u;
      std::memcpy(surface_frame->data() + destination_offset,
                  logical_frame.data() + source_offset,
                  static_cast<size_t>(logical_width) * 4u);
    }
    return true;
  }

  const std::vector<AxisSample> x_samples =
      BuildAxisSamples(logical_width, viewport.width);
  const std::vector<AxisSample> y_samples =
      BuildAxisSamples(logical_height, viewport.height);
  for (uint32_t y = 0; y < viewport.height; ++y) {
    const AxisSample& y_sample = y_samples[y];
    for (uint32_t x = 0; x < viewport.width; ++x) {
      const AxisSample& x_sample = x_samples[x];
      const uint8_t* top_left =
          logical_frame.data() +
          (static_cast<size_t>(y_sample.first) * logical_width +
           x_sample.first) *
              4u;
      const uint8_t* top_right =
          logical_frame.data() +
          (static_cast<size_t>(y_sample.first) * logical_width +
           x_sample.second) *
              4u;
      const uint8_t* bottom_left =
          logical_frame.data() +
          (static_cast<size_t>(y_sample.second) * logical_width +
           x_sample.first) *
              4u;
      const uint8_t* bottom_right =
          logical_frame.data() +
          (static_cast<size_t>(y_sample.second) * logical_width +
           x_sample.second) *
              4u;
      uint8_t* destination =
          surface_frame->data() +
          (static_cast<size_t>(viewport.top + y) * surface_width +
           viewport.left + x) *
              4u;
      for (size_t channel = 0; channel < 4u; ++channel) {
        destination[channel] = Interpolate(
            top_left[channel], top_right[channel], bottom_left[channel],
            bottom_right[channel], x_sample.fraction, y_sample.fraction);
      }
    }
  }
  return true;
}

const std::vector<uint8_t>& PrepareArtemisOpaquePresentationFrame(
    const std::vector<uint8_t>& logical_frame,
    std::vector<uint8_t>* scratch) {
  if (scratch == nullptr || logical_frame.size() % 4u != 0u) {
    return logical_frame;
  }
  bool already_opaque = true;
  for (size_t alpha = 3u; alpha < logical_frame.size(); alpha += 4u) {
    if (logical_frame[alpha] != 255u) {
      already_opaque = false;
      break;
    }
  }
  if (already_opaque) return logical_frame;

  *scratch = logical_frame;
  for (size_t alpha = 3u; alpha < scratch->size(); alpha += 4u) {
    (*scratch)[alpha] = 255u;
  }
  return *scratch;
}

void MapArtemisSurfacePointToLogical(
    const ArtemisPresentationViewport& viewport, uint32_t logical_width,
    uint32_t logical_height, double* x, double* y) {
  if (x == nullptr || y == nullptr || viewport.width == 0 ||
      viewport.height == 0 || logical_width == 0 || logical_height == 0) {
    return;
  }
  *x = (*x - viewport.left) * logical_width / viewport.width;
  *y = (*y - viewport.top) * logical_height / viewport.height;
}

void MapArtemisSurfaceDeltaToLogical(
    const ArtemisPresentationViewport& viewport, uint32_t logical_width,
    uint32_t logical_height, double* delta_x, double* delta_y) {
  if (delta_x == nullptr || delta_y == nullptr || viewport.width == 0 ||
      viewport.height == 0 || logical_width == 0 || logical_height == 0) {
    return;
  }
  *delta_x = *delta_x * logical_width / viewport.width;
  *delta_y = *delta_y * logical_height / viewport.height;
}

}  // namespace aetherinternal::artemis::runtime
