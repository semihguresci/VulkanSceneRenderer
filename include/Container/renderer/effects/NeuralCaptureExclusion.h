#pragma once

#include "Container/utility/SiteReferenceFrame.h"
#include "Container/utility/VulkanMemoryManager.h"

#include <memory>
#include <span>

namespace container::gpu {
class AllocationManager;
}

namespace container::renderer {

class NeuralCaptureGpuExclusionRegions {
public:
  using Regions = std::shared_ptr<const NeuralCaptureGpuExclusionRegions>;

  [[nodiscard]] static Regions prepare(gpu::AllocationManager& allocator, VkDevice device,
      std::span<const util::SiteNeuralCaptureExclusionRegion> regions, const Regions& previous = {});
  ~NeuralCaptureGpuExclusionRegions();
  NeuralCaptureGpuExclusionRegions(const NeuralCaptureGpuExclusionRegions&) = delete;
  NeuralCaptureGpuExclusionRegions& operator=(const NeuralCaptureGpuExclusionRegions&) = delete;

  [[nodiscard]] VkDeviceAddress address() const noexcept { return address_; }
  [[nodiscard]] uint32_t count() const noexcept { return static_cast<uint32_t>(regions_.size()); }

private:
  NeuralCaptureGpuExclusionRegions(gpu::AllocationManager& allocator,
      std::span<const util::SiteNeuralCaptureExclusionRegion> regions);

  gpu::AllocationManager& allocator_;
  std::vector<util::SiteNeuralCaptureExclusionRegion> regions_;
  gpu::AllocatedBuffer buffer_;
  VkDeviceAddress address_{};
};

} // namespace container::renderer
