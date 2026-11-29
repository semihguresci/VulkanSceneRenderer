#include "Container/renderer/bim/ViewportMeasurementAngle.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace container::renderer {
namespace {

std::optional<glm::dvec3> UnitDirection(glm::dvec3 direction) {
  if (!std::isfinite(direction.x) || !std::isfinite(direction.y) ||
      !std::isfinite(direction.z)) {
    return std::nullopt;
  }
  const double largest = std::max({std::abs(direction.x), std::abs(direction.y),
                                   std::abs(direction.z)});
  if (largest == 0.0) {
    return std::nullopt;
  }
  // Keep the normalization independent of the model's physical length scale.
  return glm::normalize(direction / largest);
}

std::optional<glm::dvec3> FacetNormal(const std::array<glm::dvec3, 3> &corners) {
  const auto ab = UnitDirection(corners[1] - corners[0]);
  const auto ac = UnitDirection(corners[2] - corners[0]);
  if (!ab || !ac) {
    return std::nullopt;
  }
  const glm::dvec3 normal = glm::cross(*ab, *ac);
  const double length = glm::length(normal);
  constexpr double collinearTolerance = 64.0 * std::numeric_limits<double>::epsilon();
  if (length <= collinearTolerance) {
    return std::nullopt;
  }
  return normal / length;
}

glm::dvec3 PerpendicularUnitDirection(glm::dvec3 direction) {
  const glm::dvec3 magnitude = glm::abs(direction);
  const std::array components{magnitude.x, magnitude.y, magnitude.z};
  const auto leastAligned = std::ranges::min_element(components) - components.begin();
  glm::dvec3 axis(0.0);
  axis[static_cast<glm::length_t>(leastAligned)] = 1.0;
  return glm::normalize(axis - direction * glm::dot(axis, direction));
}

ViewportMeasurementAngle AngleBetweenUnitDirections(glm::dvec3 start, glm::dvec3 end,
                                                    bool unoriented) {
  double cosine = glm::dot(start, end);
  if (unoriented && cosine < 0.0) {
    cosine = -cosine;
    end = -end;
  }
  const glm::dvec3 cross = glm::cross(start, end);
  const double sine = std::hypot(cross.x, cross.y, cross.z);
  // atan2 retains the angle near parallel and antiparallel directions where
  // floating-point dot products can already have rounded to ±1.
  const glm::dvec3 tangent = sine > 0.0
      ? glm::normalize(glm::cross(cross / sine, start))
      : PerpendicularUnitDirection(start);
  return {std::atan2(sine, cosine), start, tangent};
}

} // namespace

std::optional<ViewportMeasurementAngle> MeasureViewportPointAngle(
    glm::dvec3 a, glm::dvec3 vertex, glm::dvec3 c) {
  const auto first = UnitDirection(a - vertex);
  const auto second = UnitDirection(c - vertex);
  if (!first || !second) {
    return std::nullopt;
  }
  return AngleBetweenUnitDirections(*first, *second, false);
}

std::optional<ViewportMeasurementAngle> MeasureViewportEdgeAngle(
    const std::array<glm::dvec3, 2> &a, const std::array<glm::dvec3, 2> &b) {
  const auto first = UnitDirection(a[1] - a[0]);
  const auto second = UnitDirection(b[1] - b[0]);
  if (!first || !second) {
    return std::nullopt;
  }
  return AngleBetweenUnitDirections(*first, *second, true);
}

std::optional<ViewportMeasurementAngle> MeasureViewportFaceAngle(
    const std::array<glm::dvec3, 3> &a, const std::array<glm::dvec3, 3> &b) {
  const auto first = FacetNormal(a);
  const auto second = FacetNormal(b);
  if (!first || !second) {
    return std::nullopt;
  }
  return AngleBetweenUnitDirections(*first, *second, true);
}

} // namespace container::renderer
