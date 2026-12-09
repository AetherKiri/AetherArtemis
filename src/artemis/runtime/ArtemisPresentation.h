#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_PRESENTATION_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_PRESENTATION_H_

#include <cstdint>
#include <vector>

namespace aetherinternal::artemis::runtime {

struct ArtemisPresentationViewport {
  uint32_t left = 0;
  uint32_t top = 0;
  uint32_t width = 0;
  uint32_t height = 0;
};

enum class ArtemisGpuPresentationAlphaMode {
  kPreserveDestination,
  kAccumulateDestination,
};

// Native Artemis clears its GPU render target to transparent before drawing
// layers. Such a target must accumulate source alpha; preserving destination
// alpha is only valid when the target already starts opaque.
ArtemisGpuPresentationAlphaMode SelectArtemisGpuPresentationAlphaMode(
    uint32_t target_clear_argb);

ArtemisPresentationViewport ComputeArtemisPresentationViewport(
    uint32_t logical_width, uint32_t logical_height, uint32_t surface_width,
    uint32_t surface_height);

bool BuildArtemisPresentationFrame(
    const std::vector<uint8_t>& logical_frame, uint32_t logical_width,
    uint32_t logical_height, uint32_t surface_width, uint32_t surface_height,
    std::vector<uint8_t>* surface_frame);

// Host display surfaces are opaque even while the Artemis layer tree is
// temporarily empty between two scenes. Reuse the source when it is already
// opaque; otherwise return an alpha-forced copy backed by scratch.
const std::vector<uint8_t>& PrepareArtemisOpaquePresentationFrame(
    const std::vector<uint8_t>& logical_frame,
    std::vector<uint8_t>* scratch);

void MapArtemisSurfacePointToLogical(
    const ArtemisPresentationViewport& viewport, uint32_t logical_width,
    uint32_t logical_height, double* x, double* y);

void MapArtemisSurfaceDeltaToLogical(
    const ArtemisPresentationViewport& viewport, uint32_t logical_width,
    uint32_t logical_height, double* delta_x, double* delta_y);

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_PRESENTATION_H_
