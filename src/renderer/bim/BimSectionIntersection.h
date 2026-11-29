#pragma once

#include <glm/geometric.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <optional>

namespace container::renderer::bim_drawing {

// Viewport caps need a strict crossing. A drawing can also trace a mesh edge
// that lies on the section plane, for example when it follows a triangulation
// seam. A wholly coplanar triangle has no distinct cut segment.
template <typename Scalar>
[[nodiscard]] std::optional<std::array<glm::vec<3, Scalar>, 2>>
triangleSectionSegment(const std::array<glm::vec<3, Scalar>, 3> &points,
                       const std::array<Scalar, 3> &distances,
                       Scalar distanceEpsilon, Scalar pointEpsilon2,
                       bool includePlaneEdges = false) {
  const auto sideOfPlane = [distanceEpsilon](Scalar distance) {
    return distance > distanceEpsilon ? 1 : (distance < -distanceEpsilon ? -1 : 0);
  };
  const std::array<int, 3> sides{sideOfPlane(distances[0]),
                                 sideOfPlane(distances[1]),
                                 sideOfPlane(distances[2])};
  const bool hasPositive = sides[0] == 1 || sides[1] == 1 || sides[2] == 1;
  const bool hasNegative = sides[0] == -1 || sides[1] == -1 || sides[2] == -1;
  if (hasPositive && hasNegative) {
    std::array<glm::vec<3, Scalar>, 2> crossing{};
    std::size_t count = 0;
    for (std::size_t edge = 0; edge < points.size(); ++edge) {
      const std::size_t next = (edge + 1u) % points.size();
      if (sides[edge] == 0) {
        crossing[count++] = points[edge];
      } else if (sides[edge] * sides[next] == -1) {
        // Use the same interpolation direction for both faces sharing an edge.
        const std::size_t from = sides[edge] < 0 ? edge : next;
        const std::size_t to = from == edge ? next : edge;
        const Scalar t = distances[from] / (distances[from] - distances[to]);
        crossing[count++] = points[from] + (points[to] - points[from]) * t;
      }
    }
    const auto difference = crossing[0] - crossing[1];
    if (glm::dot(difference, difference) > pointEpsilon2) {
      return crossing;
    }
  } else if (includePlaneEdges && (hasPositive || hasNegative)) {
    for (std::size_t edge = 0; edge < points.size(); ++edge) {
      const std::size_t next = (edge + 1u) % points.size();
      if (sides[edge] == 0 && sides[next] == 0) {
        const auto difference = points[edge] - points[next];
        if (glm::dot(difference, difference) > pointEpsilon2) {
          return std::array{points[edge], points[next]};
        }
      }
    }
  }
  return std::nullopt;
}

} // namespace container::renderer::bim_drawing
