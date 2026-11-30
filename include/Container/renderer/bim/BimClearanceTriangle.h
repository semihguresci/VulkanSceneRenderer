#pragma once

#include <glm/vec3.hpp>

#include <array>

namespace container::renderer {

struct BimClearanceTriangleWitness {
  glm::dvec3 first{};
  glm::dvec3 second{};
  double squaredDistance{};
};

// Inputs are finite, nondegenerate world-space triangles. The first and second
// points belong to their corresponding triangles. Intersections share a witness.
[[nodiscard]] BimClearanceTriangleWitness ClosestBimClearanceTrianglePair(
    const std::array<glm::dvec3, 3>& first, const std::array<glm::dvec3, 3>& second);

} // namespace container::renderer
