#include "Container/renderer/platform/FramePresentation.h"

#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/SwapChainManager.h"

#include <stdexcept>

namespace container::renderer {

VkResult FramePresentation::acquire(std::uint64_t timeout, std::size_t slot,
                                    const gpu::FrameSyncManager& frames) {
  if (sync_) throw std::logic_error("A presentation image is already acquired");
  const auto available = frames.imageAvailable(slot);
  const auto result = target_.acquire(timeout, slot, available, imageIndex_);
  if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
    generation_ = target_.generationId();
    sync_ = FramePresentationSync{available, target_.renderFinishedForImage(imageIndex_)};
  }
  return result;
}

void FramePresentation::requireAcquired() const {
  if (!sync_ || generation_ != target_.generationId())
    throw std::logic_error("Expected an acquired image from the current swapchain generation");
}

std::uint32_t FramePresentation::imageIndex() const {
  requireAcquired();
  return imageIndex_;
}

std::optional<FramePresentationSync> FramePresentation::synchronization() const {
  if (target_.offscreen()) return {};
  requireAcquired();
  return sync_;
}

VkResult FramePresentation::present(VkQueue queue) {
  requireAcquired();
  sync_.reset();
  return target_.present(queue, imageIndex_);
}

} // namespace container::renderer
