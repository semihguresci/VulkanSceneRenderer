#pragma once

#include "Container/common/CommonVulkan.h"

#include <glm/vec2.hpp>

#include <algorithm>
#include <optional>

namespace container::renderer {

// Inner Lit tile of the Overview grid in post_process.slang.
inline constexpr float kOverviewLitTileHeight = (0.96f - 0.04f) / 4.0f - 2.0f * 0.006f;

[[nodiscard]] constexpr float overviewLitTileLineWidth(float lineWidth) {
  return std::max(1.0f, lineWidth * kOverviewLitTileHeight);
}

struct SceneViewportScissor {
  VkViewport viewport{};
  VkRect2D scissor{};
};

struct OverviewLitTileCursor {
  glm::dvec2 sceneUv{};
  VkExtent2D tileExtent{};
};

[[nodiscard]] SceneViewportScissor buildSceneViewportScissor(
    VkExtent2D extent);

// Returns a tile only when its scissor contains framebuffer pixel centers.
[[nodiscard]] std::optional<SceneViewportScissor> buildOverviewLitTileViewportScissor(
    VkExtent2D extent);

// Match the post-process shader's source UV at the framebuffer pixel under the pointer.
[[nodiscard]] std::optional<OverviewLitTileCursor> mapOverviewLitTileCursor(
    VkExtent2D extent, double cursorX, double cursorY);

void recordSceneViewportAndScissor(VkCommandBuffer commandBuffer,
                                   VkExtent2D extent);

[[nodiscard]] bool recordOverviewLitTileViewport(VkCommandBuffer commandBuffer,
                                                  VkExtent2D extent);

}  // namespace container::renderer
