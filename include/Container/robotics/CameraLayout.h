#pragma once

#include "Container/robotics/CameraPlacement.h"
#include "Container/robotics/LidarQuery.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace container::robotics {

inline constexpr size_t kCameraLayoutSamplesPerTarget = 64;
inline constexpr double kCameraLayoutSameMountMetres = 0.001;

struct CameraLayoutSurfaceSample {
  glm::dvec3 position{};
  glm::dvec3 unitNormal{};
};

enum class CameraLayoutSampleState {
  Covered, OutsideRange, OutOfFrame, LowDensity, Occluded, Unknown, Disagrees
};

struct CameraLayoutCameraEvidence {
  std::vector<CameraLayoutSampleState> samples;
  // Model-only sample counts compare an axial-depth visibility prediction to
  // the rendered ID and depth for the same surface at the same pixel centre.
  size_t predictedVisible{};
  size_t renderedVisible{};
  size_t disagreements{};
};

// Equal-area strata on the opaque target triangles in REP-103 metres.
[[nodiscard]] std::vector<CameraLayoutSurfaceSample> sampleCameraLayoutSurface(
    std::span<const std::array<glm::dvec3, 3>> triangles);

// Compute density at authored output resolution and compare model visibility
// at the preview framebuffer resolution. The optional terrain query applies
// the same scenario used by outdoor manual placement.
[[nodiscard]] CameraLayoutCameraEvidence evaluateCameraLayoutSurface(
    const CameraPlacementCandidate& previewCandidate, const SensorCameraSettings& authoredCalibration,
    std::span<const CameraLayoutSurfaceSample> samples, std::span<const float> axialDepth,
    std::span<const uint32_t> instanceIds, uint32_t instanceId, double minimumPixelsPerMetre,
    const CameraPlacementTerrainQuery& query = {});

// Use the same pinhole sample projection and density test with nearest
// optical-mesh ray hits. Only a hit on the requested entity at the sample
// depth confirms coverage. The rendered counters are reserved for image
// evidence and remain zero here.
[[nodiscard]] CameraLayoutCameraEvidence evaluateCameraLayoutRaycastSurface(
    const CameraPlacementCandidate& candidate, std::span<const CameraLayoutSurfaceSample> samples,
    std::string_view targetEntityId, double minimumPixelsPerMetre, const LidarCast& cast);

struct CameraLayoutTarget {
  CameraPlacementTargetRequirement requirement;
  size_t sampleCount{};
};

struct CameraLayoutStep {
  size_t candidateIndex{};
  double gain{};
};

struct CameraLayoutTargetEvidence {
  uint32_t instanceId{};
  size_t sampleCount{};
  size_t metSamples{};
  size_t blindSamples{};
  size_t unknownSamples{};
  std::vector<uint8_t> verifiedViews;
};

struct CameraLayoutSelection {
  std::vector<CameraLayoutStep> steps;
  std::vector<CameraLayoutTargetEvidence> targets;
  double score{};
};

// Row-major evidence by candidate and target. A sample earns credit once for
// each required distinct view. Mounts within 1 mm are mutually exclusive.
// The greatest incremental weight wins each step, with ties in input order.
[[nodiscard]] CameraLayoutSelection selectCameraLayout(
    std::span<const CameraLayoutTarget> targets, std::span<const CameraLayoutCameraEvidence> evidence,
    std::span<const CameraPlacementCandidate> candidates, size_t cameraBudget);

// Apply the same objective to an explicit feasible layout, for comparisons
// with an existing arrangement or exhaustive search over a small fixture.
[[nodiscard]] double scoreCameraLayout(
    std::span<const CameraLayoutTarget> targets, std::span<const CameraLayoutCameraEvidence> evidence,
    std::span<const CameraPlacementCandidate> candidates, std::span<const size_t> selectedCandidates);

} // namespace container::robotics
