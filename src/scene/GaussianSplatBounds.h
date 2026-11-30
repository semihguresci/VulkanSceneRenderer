#pragma once

#include "Container/scene/GaussianSplatAsset.h"

#include <cmath>
#include <limits>
#include <stdexcept>

namespace container::scene::detail {

inline void expandGaussianSplatBounds(SceneProviderBounds& bounds, const GaussianSplat& splat) {
  const glm::dmat3 rotation = glm::mat3_cast(glm::dquat(splat.rotation));
  const glm::dvec3 scale(splat.scale);
  glm::vec3 low{}, high{};
  const auto checkedFloat = [](double value) {
    if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max())
      throw std::runtime_error("Gaussian splats: splat values must be finite 32-bit floats");
    return static_cast<float>(value);
  };
  for (glm::length_t axis = 0; axis < 3; ++axis) {
    // Enclose the ellipsoid drawn by the raster kernel out to three standard
    // deviations, including rotation and anisotropy.
    const glm::dvec3 row(rotation[0][axis], rotation[1][axis], rotation[2][axis]);
    const double radius = 3.0 * glm::length(row * scale);
    const double center = splat.position[axis];
    low[axis] = checkedFloat(center - radius);
    high[axis] = checkedFloat(center + radius);
  }
  bounds.min = bounds.valid ? glm::min(bounds.min, low) : low;
  bounds.max = bounds.valid ? glm::max(bounds.max, high) : high;
  bounds.valid = true;
}

} // namespace container::scene::detail
