#include "Container/renderer/core/FrameSubmission.h"

#include "Container/utility/VkResultToString.h"

#include <array>
#include <stdexcept>

namespace container::renderer {

void FrameSubmission::submit(VkQueue queue, VkFence fence, std::string_view operation,
                             PFN_vkQueueSubmit2 submit2) const {
  if (!queue || !commandBuffer || !fence || !submit2)
    throw std::invalid_argument("Frame submission requires a queue, command buffer, fence and submit function");

  VkSubmitInfo2 info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
  VkPerformanceQuerySubmitInfoKHR performance{VK_STRUCTURE_TYPE_PERFORMANCE_QUERY_SUBMIT_INFO_KHR};
  if (performanceQueries) info.pNext = &performance;

  VkCommandBufferSubmitInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
  command.commandBuffer = commandBuffer;
  info.commandBufferInfoCount = 1;
  info.pCommandBufferInfos = &command;

  // Build transient pointers into the submit packet only for this call.
  std::array<VkSemaphoreSubmitInfo, 2> waits{}, signals{};
  if (presentation) {
    if (!presentation->imageAvailable || !presentation->renderFinished)
      throw std::invalid_argument("Frame presentation requires both acquire and render semaphores");
    auto& wait = waits[info.waitSemaphoreInfoCount++];
    wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    wait.semaphore = presentation->imageAvailable;
    wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    auto& signal = signals[info.signalSemaphoreInfoCount++];
    signal.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    signal.semaphore = presentation->renderFinished;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
  }
  const auto invalid = [](const std::optional<VkSemaphoreSubmitInfo>& dependency) {
    return dependency && (!dependency->semaphore ||
                          dependency->sType != VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
  };
  if (invalid(asyncWait) || invalid(asyncSignal))
    throw std::invalid_argument("Invalid asynchronous frame semaphore");
  if (asyncWait) waits[info.waitSemaphoreInfoCount++] = *asyncWait;
  if (asyncSignal) signals[info.signalSemaphoreInfoCount++] = *asyncSignal;
  info.pWaitSemaphoreInfos = waits.data();
  info.pSignalSemaphoreInfos = signals.data();
  gpu::requireVkSuccess(submit2(queue, 1, &info, fence), operation);
}

} // namespace container::renderer
