#include "Container/renderer/bim/ViewportMeasurementUnits.h"

#include <algorithm>
#include <cmath>

namespace container::renderer {
namespace {

bool validScale(std::optional<double> scale) {
  return scale && std::isfinite(*scale) && *scale > 0.0;
}

bool compatibleScales(double a, double b) {
  // Imported unit metadata can pass through single precision.
  return std::min(a, b) / std::max(a, b) >= 1.0 - 1e-6;
}

} // namespace

MeasurementScale ResolveMeasurementScale(
    std::span<const MeasurementPointUnits> points,
    std::optional<double> sceneMetersPerRendererUnit,
    std::optional<double> declaredMetersPerRendererUnit) {
  std::optional<double> pickedScale;
  double largestPickedScale = 0.0;
  bool hasGeometryPoint = false;
  bool hasUnknownGeometryScale = false;
  for (const auto &point : points) {
    if (!point.fromGeometry) {
      continue;
    }
    hasGeometryPoint = true;
    if (!validScale(point.metersPerRendererUnit)) {
      hasUnknownGeometryScale = true;
      continue;
    }
    const double scale = *point.metersPerRendererUnit;
    pickedScale = std::min(scale, pickedScale.value_or(scale));
    largestPickedScale = std::max(scale, largestPickedScale);
  }

  if (!hasGeometryPoint && validScale(sceneMetersPerRendererUnit)) {
    return {MeasurementUnitStatus::Known, sceneMetersPerRendererUnit};
  }
  const bool hasIncompatibleScales =
      pickedScale && !compatibleScales(*pickedScale, largestPickedScale);
  if (pickedScale && !hasUnknownGeometryScale && !hasIncompatibleScales) {
    return {MeasurementUnitStatus::Known, pickedScale};
  }
  if (validScale(declaredMetersPerRendererUnit)) {
    return {MeasurementUnitStatus::Declared, declaredMetersPerRendererUnit};
  }
  return {hasIncompatibleScales ? MeasurementUnitStatus::Incompatible
                                : MeasurementUnitStatus::Unknown,
          std::nullopt};
}

std::optional<ViewportDistance>
MeasureViewportDistance(glm::dvec3 a, glm::dvec3 b, double unitsToMeters) {
  if (!validScale(unitsToMeters)) {
    return std::nullopt;
  }
  const glm::dvec3 delta = (b - a) * unitsToMeters;
  const double horizontal = std::hypot(delta.x, delta.z);
  const double distance = std::hypot(horizontal, delta.y);
  if (!std::isfinite(distance)) {
    return std::nullopt;
  }
  return ViewportDistance{distance, horizontal, delta.y};
}

} // namespace container::renderer
