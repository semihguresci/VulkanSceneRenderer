#pragma once

#include "Container/common/CommonVMA.h"
#include "Container/utility/VulkanDevice.h"

#include <algorithm>
#include <array>
#include <optional>

namespace container::gpu {

struct DeviceHeapBudget {
  VkDeviceSize capacity{};
  VkDeviceSize available{};
};

// Query the heap used by an existing allocation. For a new asset use the
// largest local heap, since separate heaps cannot back one allocation.
[[nodiscard]] inline DeviceHeapBudget deviceHeapBudget(
    const VulkanDevice& device, VmaAllocator allocator,
    std::optional<uint32_t> memoryType = std::nullopt) {
  VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
  VkPhysicalDeviceMemoryProperties2 memory{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
  if (device.memoryBudgetEnabled()) memory.pNext = &budget;
  vkGetPhysicalDeviceMemoryProperties2(device.physicalDevice(), &memory);
  const auto& properties = memory.memoryProperties;
  if (memoryType && *memoryType >= properties.memoryTypeCount) return {};

  std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> allocatorBudgets{};
  if (!device.memoryBudgetEnabled()) vmaGetHeapBudgets(allocator, allocatorBudgets.data());
  DeviceHeapBudget result;
  for (uint32_t i = 0; i < properties.memoryHeapCount; ++i) {
    const auto& heap = properties.memoryHeaps[i];
    if (memoryType) {
      if (properties.memoryTypes[*memoryType].heapIndex != i) continue;
    } else if (!(heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) || heap.size <= result.capacity) {
      continue;
    }
    const auto usage = device.memoryBudgetEnabled() ? budget.heapUsage[i] : allocatorBudgets[i].usage;
    const auto limit = std::min(heap.size, device.memoryBudgetEnabled() ? budget.heapBudget[i] : allocatorBudgets[i].budget);
    result = {heap.size, limit > usage ? limit - usage : 0};
  }
  return result;
}

} // namespace container::gpu
