#pragma once

#include "Container/utility/SceneData.h"

#include <algorithm>
#include <cstddef>
#include <iterator>

namespace container::renderer {

[[nodiscard]] inline bool boxClipPlanesClip(
    const glm::vec3 &worldPosition, const container::gpu::SceneClipState &boxClip) {
  if (boxClip.boxClipEnabled == 0u) {
    return false;
  }

  const auto planeCount = std::min<std::size_t>(
      boxClip.boxClipPlaneCount, std::size(boxClip.boxClipPlanes));
  const bool inverted = boxClip.boxClipInvert != 0u;
  for (std::size_t index = 0; index < planeCount; ++index) {
    const auto &plane = boxClip.boxClipPlanes[index];
    // As in the shader, a point on a face is part of the box interior.
    if (glm::dot(glm::vec3(plane), worldPosition) + plane.w < 0.0f) {
      return !inverted;
    }
  }
  return inverted;
}

}  // namespace container::renderer
