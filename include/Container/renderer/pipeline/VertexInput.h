#pragma once

#include "Container/common/CommonVulkan.h"
#include "Container/geometry/Vertex.h"

#include <array>
#include <cstddef>

namespace container::renderer {

[[nodiscard]] constexpr VkVertexInputBindingDescription vertexBindingDescription() {
  return {0, sizeof(geometry::Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
}

[[nodiscard]] constexpr std::array<VkVertexInputAttributeDescription, 7>
vertexAttributeDescriptions() {
  using geometry::Vertex;
  return {{
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, position)},
      {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, color)},
      {2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, texCoord)},
      {3, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, normal)},
      {4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vertex, tangent)},
      {5, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, texCoord1)},
      // Locations 6 and 7 belong to the temporal previous-position/normal stream.
      {8, 0, VK_FORMAT_R32_SFLOAT, offsetof(Vertex, colorAlpha)},
  }};
}

}  // namespace container::renderer
