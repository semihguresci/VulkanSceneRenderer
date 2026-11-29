#pragma once

#include <glm/vec3.hpp>

#include <optional>
#include <span>
#include <vector>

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

struct ViewportRulerDistance {
  std::vector<ViewportDistance> segments;
  // The horizontal total follows the chain projected onto the project ground
  // plane. Elevation is signed from the first point to the last.
  ViewportDistance total{};
  ViewportDistance endpointSpan{};
};

// IFC and glTF project up is normalized to renderer +Y before measurement.
// Use the same resolved calibration for the full chain and its endpoint span.
[[nodiscard]] std::optional<ViewportRulerDistance>
MeasureViewportRuler(std::span<const glm::dvec3> positions, double unitsToMeters);

enum class MeasurementDisplayUnit { Meters, Centimeters, Millimeters };

struct MeasurementDisplayUnits {
  double multiplier{1.0};
  const char *suffix{"m"};
};

// Apply the multiplier only to formatted values. Canonical measurements stay
// in metres when calibrated, or in renderer units when the scale is unknown.
[[nodiscard]] MeasurementDisplayUnits GetMeasurementDisplayUnits(
    MeasurementDisplayUnit unit, bool hasPhysicalScale);
[[nodiscard]] MeasurementDisplayUnits GetMeasurementAreaDisplayUnits(
    MeasurementDisplayUnit unit, bool hasPhysicalScale);
[[nodiscard]] MeasurementDisplayUnits GetMeasurementVolumeDisplayUnits(
    MeasurementDisplayUnit unit, bool hasPhysicalScale);

} // namespace container::renderer
