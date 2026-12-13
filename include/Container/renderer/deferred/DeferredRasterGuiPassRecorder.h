#pragma once

#include "Container/renderer/core/RenderOverlay.h"
#include "Container/common/CommonVulkan.h"

namespace container::renderer {

struct DeferredRasterGuiPassRecordInputs {
  VkCommandBuffer commandBuffer{VK_NULL_HANDLE};
  RenderOverlay *overlay{nullptr};
};

[[nodiscard]] bool
recordDeferredRasterGuiPass(const DeferredRasterGuiPassRecordInputs &inputs);

} // namespace container::renderer
