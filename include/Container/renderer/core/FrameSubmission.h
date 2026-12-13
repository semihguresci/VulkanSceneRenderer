#pragma once

#include <vulkan/vulkan.h>

#include <optional>
#include <string_view>

namespace container::renderer {

// Binary semaphores belong to different lifetimes. Acquire waits follow the
// frame slot, while the signal must follow the actual image acquired for it.
struct FramePresentationSync {
  VkSemaphore imageAvailable{};
  VkSemaphore renderFinished{};
};

struct FrameSubmission {
  VkCommandBuffer commandBuffer{};
  std::optional<FramePresentationSync> presentation{};
  std::optional<VkSemaphoreSubmitInfo> asyncWait{};
  std::optional<VkSemaphoreSubmitInfo> asyncSignal{};
  bool performanceQueries{};

  // The host serializes queue access, resets a retired fence just before
  // submission, and retains referenced resources through fence completion.
  // Any async semaphore extension chains must remain valid through submit().
  // Publish work only after success. An exception leaves no fence to await.
  void submit(VkQueue queue, VkFence fence,
              std::string_view operation = "Could not submit the renderer frame",
              PFN_vkQueueSubmit2 submit2 = vkQueueSubmit2) const;
};

} // namespace container::renderer
