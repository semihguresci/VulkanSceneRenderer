#pragma once

#include "Container/utility/AllocationManager.h"
#include "Container/utility/SceneData.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <stdexcept>

namespace container::renderer::scene_buffer {

// The caller retires the previous readers before writing or replacing buffers.
inline void writeToBuffer(
    gpu::AllocationManager& allocationManager,
    const gpu::AllocatedBuffer& buffer,
    const void* data,
    size_t size) {
  void* mapped = buffer.allocation_info.pMappedData;
  bool mappedHere = false;
  if (mapped == nullptr) {
    if (vmaMapMemory(allocationManager.memoryManager()->allocator(),
                     buffer.allocation, &mapped) != VK_SUCCESS) {
      throw std::runtime_error("failed to map buffer for writing");
    }
    mappedHere = true;
  }

  std::memcpy(mapped, data, size);
  if (vmaFlushAllocation(allocationManager.memoryManager()->allocator(),
                         buffer.allocation, 0,
                         static_cast<VkDeviceSize>(size)) != VK_SUCCESS) {
    if (mappedHere) {
      vmaUnmapMemory(allocationManager.memoryManager()->allocator(),
                     buffer.allocation);
    }
    throw std::runtime_error("failed to flush buffer after writing");
  }

  if (mappedHere) {
    vmaUnmapMemory(allocationManager.memoryManager()->allocator(),
                   buffer.allocation);
  }
}

// Returns true if the buffer changed and descriptors need a refresh.
inline bool ensureObjectBufferCapacity(
    gpu::AllocationManager& allocationManager,
    gpu::AllocatedBuffer& objectBuffer,
    size_t& objectBufferCapacity,
    size_t requiredObjectCount,
    VkBufferUsageFlags additionalUsage = 0) {
  const size_t required = std::max<size_t>(1, requiredObjectCount);
  if (objectBuffer.buffer != VK_NULL_HANDLE &&
      objectBufferCapacity >= required) {
    return false;
  }

  if (objectBuffer.buffer != VK_NULL_HANDLE) {
    allocationManager.destroyBuffer(objectBuffer);
    objectBufferCapacity = 0;
  }

  objectBuffer = allocationManager.createBuffer(
      sizeof(gpu::ObjectData) * required, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | additionalUsage,
      VMA_MEMORY_USAGE_AUTO,
      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
          VMA_ALLOCATION_CREATE_MAPPED_BIT);
  objectBufferCapacity = required;
  return true;
}

} // namespace container::renderer::scene_buffer
