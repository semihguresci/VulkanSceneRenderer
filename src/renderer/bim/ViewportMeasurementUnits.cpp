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

std::optional<ViewportRulerDistance>
MeasureViewportRuler(std::span<const glm::dvec3> positions, double unitsToMeters) {
  if (positions.size() < 2u) {
    return std::nullopt;
  }

  const auto endpointSpan = MeasureViewportDistance(positions.front(), positions.back(),
                                                     unitsToMeters);
  if (!endpointSpan) {
    return std::nullopt;
  }

  ViewportRulerDistance result{};
  result.endpointSpan = *endpointSpan;
  result.total.elevationDelta = endpointSpan->elevationDelta;
  result.segments.reserve(positions.size() - 1u);
  for (size_t index = 1; index < positions.size(); ++index) {
    const auto segment = MeasureViewportDistance(positions[index - 1u], positions[index],
                                                 unitsToMeters);
    if (!segment) {
      return std::nullopt;
    }
    result.segments.push_back(*segment);
    result.total.distance += segment->distance;
    result.total.horizontalDistance += segment->horizontalDistance;
  }
  if (!std::isfinite(result.total.distance) || !std::isfinite(result.total.horizontalDistance)) {
    return std::nullopt;
  }
  return result;
}

MeasurementDisplayUnits GetMeasurementDisplayUnits(MeasurementDisplayUnit unit,
                                                   bool hasPhysicalScale) {
  if (!hasPhysicalScale) {
    return {1.0, "renderer units"};
  }
  switch (unit) {
  case MeasurementDisplayUnit::Meters:
    return {1.0, "m"};
  case MeasurementDisplayUnit::Centimeters:
    return {100.0, "cm"};
  case MeasurementDisplayUnit::Millimeters:
    return {1000.0, "mm"};
  }
  return {};
}

MeasurementDisplayUnits GetMeasurementAreaDisplayUnits(MeasurementDisplayUnit unit,
                                                       bool hasPhysicalScale) {
  const auto linear = GetMeasurementDisplayUnits(unit, hasPhysicalScale);
  const char *suffix = "m\xC2\xB2";
  if (!hasPhysicalScale)
    suffix = "renderer units\xC2\xB2";
  else if (unit == MeasurementDisplayUnit::Centimeters)
    suffix = "cm\xC2\xB2";
  else if (unit == MeasurementDisplayUnit::Millimeters)
    suffix = "mm\xC2\xB2";
  return {linear.multiplier * linear.multiplier, suffix};
}

MeasurementDisplayUnits GetMeasurementVolumeDisplayUnits(MeasurementDisplayUnit unit,
                                                         bool hasPhysicalScale) {
  const auto linear = GetMeasurementDisplayUnits(unit, hasPhysicalScale);
  const char *suffix = "m\xC2\xB3";
  if (!hasPhysicalScale)
    suffix = "renderer units\xC2\xB3";
  else if (unit == MeasurementDisplayUnit::Centimeters)
    suffix = "cm\xC2\xB3";
  else if (unit == MeasurementDisplayUnit::Millimeters)
    suffix = "mm\xC2\xB3";
  return {linear.multiplier * linear.multiplier * linear.multiplier, suffix};
}

} // namespace container::renderer
