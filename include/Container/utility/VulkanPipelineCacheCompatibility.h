#pragma once

#include "Container/utility/PersistentPipelineCache.h"

#include <algorithm>
#include <tuple>
#include <vulkan/vulkan.h>

namespace container::gpu {

inline util::PipelineCacheCompatibility pipelineCacheCompatibility(
    const VkPhysicalDeviceProperties& properties) noexcept {
  util::PipelineCacheCompatibility compatibility{
      .vendorId = properties.vendorID,
      .deviceId = properties.deviceID,
      .driverVersion = properties.driverVersion};
  static_assert(VK_UUID_SIZE == std::tuple_size_v<decltype(compatibility.uuid)>);
  std::ranges::copy(properties.pipelineCacheUUID, compatibility.uuid.begin());
  return compatibility;
}

} // namespace container::gpu
