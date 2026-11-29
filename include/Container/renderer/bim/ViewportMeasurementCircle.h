#pragma once

#include <glm/vec3.hpp>

#include <cstddef>
#include <span>

namespace container::renderer {

enum class MeasurementCircleInput { RimPoints, ClosedBoundary };

enum class MeasurementCircleStatus {
  Valid,
  InsufficientPoints,
  NonFinitePoint,
  Degenerate,
  NonPlanar,
  InsufficientArc,
  NonCircular,
};

struct ViewportMeasurementCircle {
  MeasurementCircleStatus status{MeasurementCircleStatus::InsufficientPoints};
  glm::dvec3 center{0.0};
  glm::dvec3 axis{0.0};
  double radius{};
  double radialRms{};
  double radialMaximum{};
  double planarityMaximum{};
  double radialTolerance{};
  double planarityTolerance{};
  double coverageDegrees{};
  size_t sampleCount{};

  [[nodiscard]] bool valid() const { return status == MeasurementCircleStatus::Valid; }
  [[nodiscard]] double relativeRadialRms() const { return radius > 0.0 ? radialRms / radius : 0.0; }
};

// Fits exact distinct samples in the renderer's world frame. ClosedBoundary
// assumes the caller verified an unbranched closed source edge loop. The
// support minimums are 3 samples and 90 degrees for rim points, or 6 samples
// and 270 degrees for a closed boundary. Coverage omits the largest angular
// gap. Maximum radial/plane deviation limits are 1% and 0.5% of the radius.
// The axis has unit length and its largest-magnitude component is positive.
// All lengths are in renderer units. Rejected fits can carry diagnostic residuals,
// but only Valid results give a qualified center, axis, or radius.
[[nodiscard]] ViewportMeasurementCircle FitViewportMeasurementCircle(
    std::span<const glm::dvec3> worldPoints,
    MeasurementCircleInput input = MeasurementCircleInput::RimPoints);

[[nodiscard]] const char *MeasurementCircleStatusText(MeasurementCircleStatus status);

} // namespace container::renderer
