#pragma once

#include "Container/robotics/SensorCamera.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace container::robotics {

inline constexpr size_t kCameraPlacementMaxCandidates = 32;
inline constexpr size_t kCameraPlacementMaxTargets = 512;
inline constexpr size_t kCameraPlacementMaxTargetTriangles = 500'000;

struct CameraPlacementCandidate {
  std::string name;
  SensorCameraSettings settings;
  SensorCameraFrame frame;
};

struct CameraPlacementRecipe {
  // Paths returned by load are absolute. The file stores a relative path
  // when the label map and recipe are on the same filesystem volume.
  std::filesystem::path labelPath;
  std::string labelSha256;
  std::vector<CameraPlacementCandidate> candidates;
  // Normalized into ascending order by the loader.
  std::vector<uint32_t> targetInstanceIds;
};

[[nodiscard]] CameraPlacementRecipe loadCameraPlacementRecipe(const std::filesystem::path& path);
void writeCameraPlacementRecipe(const std::filesystem::path& path, const CameraPlacementRecipe& recipe);
void writeCameraPlacementSensorSpec(const std::filesystem::path& path, const CameraPlacementCandidate& candidate);

// Preserve the calibrated image rays when rendering into a different raster.
[[nodiscard]] SensorCameraSettings fitCameraPlacementCalibration(const SensorCameraSettings& settings,
                                                                  uint32_t width, uint32_t height);

enum class CameraTargetVisibility { Visible, Occluded, OutOfFrame, OutsideRange, Ambiguous };

struct CameraTargetVisibilityResult {
  CameraTargetVisibility state{CameraTargetVisibility::Ambiguous};
  uint64_t visiblePixels{};
  uint64_t projectedSamples{};
  uint64_t closerDepthSamples{};
  uint64_t unresolvedSamples{};
  bool analysisLimited{};
};

// visiblePixels is an exact label histogram count. For a zero count, test
// the target's REP-103 metre triangles against the same top-left camera raster.
// The occlusion evidence bounds the nearest target depth at each possible pixel
// centre, allowing 1/16 px of raster quantization. It needs at least four
// samples, all with strictly closer, positive scene depth. Separation must
// exceed 0.1 mm or 20 ppm of target depth, whichever is greater.
// An empty axialDepth span still allows geometric frame and range rejection.
[[nodiscard]] CameraTargetVisibilityResult analyzeCameraTargetVisibility(
    const CameraPlacementCandidate& candidate,
    std::span<const std::array<glm::dvec3, 3>> triangles,
    std::span<const float> axialDepth, uint64_t visiblePixels);

} // namespace container::robotics
