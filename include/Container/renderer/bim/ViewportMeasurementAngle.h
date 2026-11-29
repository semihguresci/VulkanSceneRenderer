#pragma once

#include <glm/vec3.hpp>

#include <array>
#include <optional>

namespace container::renderer {

struct ViewportMeasurementAngle {
  double radians{};
  // Unit axes for drawing the arc in the picked world-space plane.
  glm::dvec3 startDirection{};
  glm::dvec3 arcTangent{};
};

// Interior angle A–B–C in [0, pi], with B as the vertex.
[[nodiscard]] std::optional<ViewportMeasurementAngle>
MeasureViewportPointAngle(glm::dvec3 a, glm::dvec3 vertex, glm::dvec3 c);

// Smaller angle between the two unoriented edge directions in [0, pi/2].
[[nodiscard]] std::optional<ViewportMeasurementAngle> MeasureViewportEdgeAngle(
    const std::array<glm::dvec3, 2> &a, const std::array<glm::dvec3, 2> &b);

// Smaller angle between two planar facets in [0, pi/2]. Input corners are
// already transformed into world space, including any nonuniform scale.
[[nodiscard]] std::optional<ViewportMeasurementAngle> MeasureViewportFaceAngle(
    const std::array<glm::dvec3, 3> &a, const std::array<glm::dvec3, 3> &b);

} // namespace container::renderer
