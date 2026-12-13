#pragma once

#include "Container/renderer/core/FrameSubmission.h"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace container::gpu {
class FrameSyncManager;
class SwapChainManager;
}

namespace container::renderer {

// A single frame's borrowed WSI state. SwapChainManager owns the generation,
// retires acquires and drains abandoned images on recreation or shutdown.
class FramePresentation {
 public:
  explicit FramePresentation(gpu::SwapChainManager& target) : target_(target) {}
  FramePresentation(const FramePresentation&) = delete;
  FramePresentation& operator=(const FramePresentation&) = delete;

  [[nodiscard]] VkResult acquire(std::uint64_t timeout, std::size_t slot,
                                 const gpu::FrameSyncManager& frames);
  [[nodiscard]] std::uint32_t imageIndex() const;
  [[nodiscard]] std::optional<FramePresentationSync> synchronization() const;
  [[nodiscard]] VkResult present(VkQueue queue);

 private:
  void requireAcquired() const;

  gpu::SwapChainManager& target_;
  std::uint64_t generation_{};
  std::uint32_t imageIndex_{};
  std::optional<FramePresentationSync> sync_;
};

} // namespace container::renderer
