#pragma once

#include <glm/vec3.hpp>

#include <algorithm>
#include <limits>
#include <numeric>

namespace container::renderer::detail {

struct BimSolidBounds {
  glm::dvec3 min{std::numeric_limits<double>::infinity()};
  glm::dvec3 max{-std::numeric_limits<double>::infinity()};

  void Include(const glm::dvec3& point) {
    for (int axis = 0; axis < 3; ++axis) {
      min[axis] = std::min(min[axis], point[axis]);
      max[axis] = std::max(max[axis], point[axis]);
    }
  }

  [[nodiscard]] glm::dvec3 Center() const {
    return {std::midpoint(min.x, max.x), std::midpoint(min.y, max.y),
            std::midpoint(min.z, max.z)};
  }

  [[nodiscard]] bool HasPositiveExtent() const {
    return min.x < max.x && min.y < max.y && min.z < max.z;
  }
};

} // namespace container::renderer::detail
