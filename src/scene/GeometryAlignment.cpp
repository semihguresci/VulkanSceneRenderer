#include "Container/scene/GeometryAlignment.h"

#include <glm/geometric.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <tuple>

namespace container::scene {
namespace {

constexpr double kAxisTolerance = 64.0 * std::numeric_limits<double>::epsilon();

bool Finite(glm::dvec3 value) {
  return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

std::optional<glm::dvec3> UnitDirection(glm::dvec3 delta) {
  if (!Finite(delta)) return std::nullopt;
  const double scale = std::max({std::abs(delta.x), std::abs(delta.y), std::abs(delta.z)});
  if (scale == 0.0) return std::nullopt;
  return glm::normalize(delta / scale);
}

std::optional<glm::dvec3> FeatureAxis(GeometryAlignmentMode mode, const GeometryAlignmentFeature &feature) {
  if (mode == GeometryAlignmentMode::Edge && feature.worldEdge) {
    const auto &[a, b] = *feature.worldEdge;
    // Neighboring facets can list the same mesh edge in opposite directions.
    const bool reverse = std::tie(b.x, b.y, b.z) < std::tie(a.x, a.y, a.z);
    return UnitDirection(reverse ? a - b : b - a);
  }
  if (mode != GeometryAlignmentMode::Face || !feature.worldFace) return std::nullopt;
  const auto &[a, b, c] = *feature.worldFace;
  const auto ab = UnitDirection(b - a);
  const auto ac = UnitDirection(c - a);
  if (!ab || !ac) return std::nullopt;
  // Use normalized sides so degeneracy depends on their angle rather than on
  // the units, uniform object scale, or distance of the face from the origin.
  const auto cross = glm::cross(*ab, *ac);
  const double length = glm::length(cross);
  if (length <= kAxisTolerance) return std::nullopt;
  return cross / length;
}

glm::dmat3 ShortestRotation(glm::dvec3 from, glm::dvec3 to) {
  const auto cross = glm::cross(from, to);
  const double sine = glm::length(cross);
  const double cosine = std::clamp(glm::dot(from, to), -1.0, 1.0);
  if (sine > kAxisTolerance) {
    return glm::mat3_cast(glm::angleAxis(std::atan2(sine, cosine), cross / sine));
  }
  if (cosine >= 0.0) return glm::dmat3(1.0);

  glm::length_t leastAligned = 0;
  for (glm::length_t axis = 1; axis < 3; ++axis) {
    if (std::abs(from[axis]) < std::abs(from[leastAligned])) leastAligned = axis;
  }
  glm::dvec3 basis(0.0);
  basis[leastAligned] = 1.0;
  const auto perpendicular = glm::normalize(glm::cross(from, basis));
  return glm::mat3_cast(glm::angleAxis(std::numbers::pi, perpendicular));
}

} // namespace

std::optional<GeometryAlignmentResult> SolveGeometryAlignment(
    GeometryAlignmentMode mode, const GeometryAlignmentFeature &moving,
    const GeometryAlignmentFeature &fixed, bool reverse, double signedOffset) {
  if (!Finite(moving.anchor) || !Finite(fixed.anchor)) return std::nullopt;
  if (mode == GeometryAlignmentMode::Point) {
    return GeometryAlignmentResult{.movingAnchor = moving.anchor, .targetAnchor = fixed.anchor};
  }
  if (!std::isfinite(signedOffset)) return std::nullopt;
  const auto movingAxis = FeatureAxis(mode, moving);
  const auto fixedAxis = FeatureAxis(mode, fixed);
  if (!movingAxis || !fixedAxis) return std::nullopt;
  const auto targetAnchor = fixed.anchor + signedOffset * *fixedAxis;
  if (!Finite(targetAnchor)) return std::nullopt;
  const auto targetAxis = reverse ? -*fixedAxis : *fixedAxis;
  return GeometryAlignmentResult{.rotation = ShortestRotation(*movingAxis, targetAxis),
      .movingAnchor = moving.anchor, .targetAnchor = targetAnchor, .fixedAxis = *fixedAxis};
}

} // namespace container::scene
