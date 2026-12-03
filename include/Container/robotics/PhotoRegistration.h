#pragma once

#include "Container/robotics/SensorCamera.h"

#include <glm/vec2.hpp>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace container::robotics {

inline constexpr size_t kPhotoRegistrationMinFitPoints = 6;
inline constexpr size_t kPhotoRegistrationMaxPoints = 128;
inline constexpr double kPhotoRegistrationDefaultThresholdPixels = 3.0;

struct PhotoRegistrationPoint {
  glm::dvec3 projectMetres{};
  // Recorded photo grid, with the top-left image edge at (0, 0) and each
  // pixel centre offset by (0.5, 0.5) from its integer row and column.
  glm::dvec2 imagePixel{};
  bool checkOnly{};
};

struct PhotoRegistrationResidual {
  glm::dvec2 projectedPixel{};
  double errorPixels{};
  bool inlier{};
  // A point behind the solved camera has no projection or error measurement.
  // Both numeric fields are zero in that case.
  bool projectable{};
};

struct PhotoRegistrationFit {
  // Proper rigid transform from renderer camera axes (+X right, +Y up,
  // -Z forward) to project metres. The solve uses +X right, +Y down and
  // +Z forward from the photograph, then rotates 180 degrees about X.
  glm::dmat4 projectFromCamera{1.0};
  std::vector<PhotoRegistrationResidual> residuals;
  double inlierRmsPixels{};
  std::optional<double> checkRmsPixels;
  size_t inlierCount{};
};

// Uses only the image dimensions, pinhole and optional Brown-Conrady lens.
// Photo dimensions can exceed the robotics sensor raster pixel limit.
void validatePhotoRegistrationCalibration(const SensorCameraSettings& settings);

// Convert between the ideal pinhole raster and the recorded photo raster.
// Return nullopt when a mapping is nonfinite or the lens is locally singular.
[[nodiscard]] std::optional<glm::dvec2> distortPhotoPixel(
    const SensorCameraSettings& settings, glm::dvec2 idealPixel);
[[nodiscard]] std::optional<glm::dvec2> undistortPhotoPixel(
    const SensorCameraSettings& settings, glm::dvec2 distortedPixel);

[[nodiscard]] std::optional<glm::dvec2> projectPhotoLandmark(
    const SensorCameraSettings& settings, const glm::dmat4& projectFromCamera,
    const glm::dvec3& projectMetres);

// Fit at least six well-distributed noncoplanar landmarks. The threshold is
// measured in recorded pixels and must lie in (0, 100]. Throws for an invalid
// or ambiguous solve. Withheld points contribute only to the residual report.
[[nodiscard]] PhotoRegistrationFit solvePhotoRegistration(
    const SensorCameraSettings& settings, std::span<const PhotoRegistrationPoint> points,
    double inlierThresholdPixels = kPhotoRegistrationDefaultThresholdPixels);

} // namespace container::robotics
