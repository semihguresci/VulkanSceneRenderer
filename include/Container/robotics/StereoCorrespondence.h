#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace container::robotics {

struct SensorCameraSettings;

enum class StereoMatchStatus : uint32_t {
  Valid = 0,
  InvalidSourceDepth = 1,
  OutOfImage = 2,
  Occluded = 3,
  InvalidTargetDepth = 4,
  Unresolved = 5,
};

struct StereoSurfacePixel {
  float axialDepthMeters{};
  uint32_t objectId{}; // Comparable across the pair, or zero when unknown.
};

struct StereoDisparityPlane {
  // Source x minus the projected x in the other eye, in pixels. Invalid
  // matches use NaN. A valid correspondence can have exactly zero disparity.
  std::vector<float> disparityPixels;
  std::vector<uint32_t> status;
};

struct StereoCorrespondence {
  StereoDisparityPlane left, right;
};

// Rectified pinhole cameras have equal image size, focal lengths, vertical
// principal point and clipping planes. The right optical center is translated
// along the left camera's positive X axis by baselineMeters. Depth is axial
// metres in both top-down, tightly packed grids. Correspondences test the other
// eye's depth at the projected location before marking a match valid.
[[nodiscard]] StereoCorrespondence computeStereoCorrespondence(
    const SensorCameraSettings& left, const SensorCameraSettings& right, double baselineMeters,
    std::span<const StereoSurfacePixel> leftSurface, std::span<const StereoSurfacePixel> rightSurface);

} // namespace container::robotics
