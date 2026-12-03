#include <limits>

#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/VkResultToString.h"

namespace container::gpu {

FrameSyncManager::FrameSyncManager(VkDevice device, size_t framesInFlight, bool usePresentation)
    : device_(device), framesInFlight_(framesInFlight), usePresentation_(usePresentation) {}

FrameSyncManager::~FrameSyncManager() { cleanup(); }

void FrameSyncManager::initialize() {
  // If someone calls initialize twice, don't accumulate resources.
  cleanup();

  VkFenceCreateInfo fenceInfo{};
  fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

  if (usePresentation_) {
    VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    imageAvailableSemaphores_.resize(framesInFlight_);
    for (auto& semaphore : imageAvailableSemaphores_) {
      requireVkSuccess(createOwnedSemaphore(device_, &semaphoreInfo, nullptr, &semaphore),
                       "Could not create the image-available semaphore");
    }
  }

  inFlightFences_.resize(framesInFlight_);
  for (auto& fence : inFlightFences_) {
    requireVkSuccess(createOwnedFence(device_, &fenceInfo, nullptr, &fence),
                     "Could not create the frame fence");
  }
}

void FrameSyncManager::cleanup() {
  // The host retires GPU work before teardown. Fence waits here could throw
  // from the destructor after device loss.
  for (VkSemaphore sem : imageAvailableSemaphores_) {
    if (sem != VK_NULL_HANDLE) {
      destroyOwnedSemaphore(device_, sem, nullptr);
    }
  }
  imageAvailableSemaphores_.clear();

  for (VkFence f : inFlightFences_) {
    if (f != VK_NULL_HANDLE) {
      destroyOwnedFence(device_, f, nullptr);
    }
  }
  inFlightFences_.clear();
}

VkSemaphore FrameSyncManager::imageAvailable(size_t frameIndex) const {
  return imageAvailableSemaphores_.at(frameIndex);
}

VkFence FrameSyncManager::fence(size_t frameIndex) const {
  return inFlightFences_.at(frameIndex);
}

void FrameSyncManager::waitForFrame(size_t frameIndex) const {
  const VkFence fence = inFlightFences_.at(frameIndex);
  requireVkSuccess(vkWaitForFences(device_, 1, &fence, VK_TRUE,
                                  std::numeric_limits<uint64_t>::max()),
                   "Could not wait for the frame fence");
}

void FrameSyncManager::waitForAllFrames() const {
  if (inFlightFences_.empty()) return;

  const VkResult result = vkWaitForFences(
      device_, static_cast<uint32_t>(inFlightFences_.size()),
      inFlightFences_.data(), VK_TRUE,
      std::numeric_limits<uint64_t>::max());
  requireVkSuccess(result, "Could not wait for all in-flight frames");
}

void FrameSyncManager::resetFence(size_t frameIndex) const {
  const VkFence fence = inFlightFences_.at(frameIndex);
  requireVkSuccess(vkResetFences(device_, 1, &fence),
                   "Could not reset the frame fence");
}

}  // namespace container::gpu
