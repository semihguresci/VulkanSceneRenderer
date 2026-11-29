#pragma once

#include <glm/vec3.hpp>

#include <optional>
#include <span>

namespace container::renderer {

struct MeasurementPointUnits {
  bool fromGeometry{};
  std::optional<double> metersPerRendererUnit{};
};

enum class MeasurementUnitStatus { Known, Declared, Unknown, Incompatible };

struct MeasurementScale {
  MeasurementUnitStatus status{MeasurementUnitStatus::Unknown};
  std::optional<double> metersPerRendererUnit{};
};

// Numeric coordinates use the picked geometry's shared calibration, or the
// scene's calibration if every point was entered numerically.
[[nodiscard]] MeasurementScale ResolveMeasurementScale(
    std::span<const MeasurementPointUnits> points,
    std::optional<double> sceneMetersPerRendererUnit,
    std::optional<double> declaredMetersPerRendererUnit);

struct ViewportDistance {
  double distance{};
  double horizontalDistance{};
  double elevationDelta{};
};

// Both points are in the same local renderer frame. Survey offsets are display
// metadata and do not enter this subtraction. Use a factor of one for scene units.
[[nodiscard]] std::optional<ViewportDistance>
MeasureViewportDistance(glm::dvec3 a, glm::dvec3 b, double unitsToMeters);

} // namespace container::renderer
