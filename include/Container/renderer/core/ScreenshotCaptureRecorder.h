#pragma once

#include "Container/common/CommonVulkan.h"

namespace container::renderer {

struct ScreenshotCopyInputs {
  VkCommandBuffer commandBuffer{VK_NULL_HANDLE};
  VkImage sourceImage{VK_NULL_HANDLE};
  VkBuffer readbackBuffer{VK_NULL_HANDLE};
  VkExtent2D extent{};
  // Final layout of the target's post-process render pass, restored after copy.
  VkImageLayout sourceLayout{VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
};

[[nodiscard]] bool hasScreenshotCopyWork(const ScreenshotCopyInputs& inputs);

void recordScreenshotCaptureCopy(const ScreenshotCopyInputs& inputs);
void recordLinearCaptureHostBarrier(VkCommandBuffer commandBuffer, VkBuffer readbackBuffer);

}  // namespace container::renderer
