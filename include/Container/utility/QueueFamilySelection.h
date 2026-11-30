#pragma once

#include "Container/common/VulkanTypes.h"

#include <cstdint>
#include <span>

namespace container::gpu {

struct QueueFamilySupport {
  VkQueueFlags flags;
  uint32_t queueCount;
  bool present;
};

[[nodiscard]] inline bool supportsRenderQueue(VkQueueFlags flags) {
  constexpr VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
  return (flags & required) == required;
}

[[nodiscard]] inline std::optional<uint32_t> selectHeadlessGraphicsFamily(
    std::span<const VkQueueFamilyProperties> families) {
  for (uint32_t i = 0; i < families.size(); ++i) {
    const auto& family = families[i];
    if (family.queueCount != 0 && supportsRenderQueue(family.queueFlags)) return i;
  }
  return std::nullopt;
}

[[nodiscard]] inline QueueFamilyIndices selectQueueFamilies(
    std::span<const QueueFamilySupport> families) {
  QueueFamilyIndices fallback{};
  for (uint32_t i = 0; i < families.size(); ++i) {
    const auto& family = families[i];
    if (family.queueCount == 0) continue;

    if (supportsRenderQueue(family.flags)) {
      if (family.present) return {i, i};
      if (!fallback.graphicsFamily) fallback.graphicsFamily = i;
    }
    if (family.present && !fallback.presentFamily) fallback.presentFamily = i;
  }
  return fallback;
}

}  // namespace container::gpu
