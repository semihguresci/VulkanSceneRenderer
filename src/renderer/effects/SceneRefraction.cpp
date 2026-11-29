#include "Container/renderer/effects/SceneRefraction.h"

#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/core/RenderGraph.h"
#include "Container/renderer/deferred/DeferredRasterFrameState.h"
#include "Container/renderer/resources/FrameResourceRegistry.h"

#include <array>

namespace container::renderer {
namespace {

constexpr auto kReadOnly = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr auto kCopySource = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
constexpr auto kCopyDestination = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
constexpr auto kFragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
constexpr auto kTransfers = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
constexpr auto kCopies = VK_PIPELINE_STAGE_2_COPY_BIT;
constexpr auto kAllCommands = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
constexpr auto kMemoryReadWrite = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
constexpr VkDeviceSize kAvailabilityBytes = 16;

VkImageMemoryBarrier2 imageBarrier(VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
                                  VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                                  VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
  return {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
          .srcStageMask = srcStage, .srcAccessMask = srcAccess,
          .dstStageMask = dstStage, .dstAccessMask = dstAccess,
          .oldLayout = oldLayout, .newLayout = newLayout,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
}

VkBufferMemoryBarrier2 availabilityBarrier(VkBuffer buffer, bool canUpdate) {
  return {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
          .srcStageMask = kTransfers, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
          .dstStageMask = kFragment | (canUpdate ? kTransfers : 0),
          .dstAccessMask = VK_ACCESS_2_UNIFORM_READ_BIT | (canUpdate ? VK_ACCESS_2_TRANSFER_WRITE_BIT : 0),
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .buffer = buffer, .offset = 0, .size = kAvailabilityBytes};
}

void recordSceneRefractionSnapshot(VkCommandBuffer command, const FrameRecordParams& frame) {
  const auto& refraction = frame.runtime.sceneRefraction;
  const auto* sceneColor = frame.imageBinding(frame.runtime.activeTechnique, "scene-color");
  if (!sceneColor || !sceneColor->image)
    return;

  const std::array start{
      imageBarrier(sceneColor->image, kReadOnly, kCopySource, kAllCommands, kMemoryReadWrite,
                   kCopies, VK_ACCESS_2_TRANSFER_READ_BIT),
      imageBarrier(refraction.colorSnapshot, kReadOnly, kCopyDestination, kAllCommands, kMemoryReadWrite,
                   kCopies, VK_ACCESS_2_TRANSFER_WRITE_BIT)};
  const VkDependencyInfo before{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .imageMemoryBarrierCount = static_cast<uint32_t>(start.size()), .pImageMemoryBarriers = start.data()};
  vkCmdPipelineBarrier2(command, &before);

  constexpr VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  const VkImageCopy region{layer, {}, layer, {}, {sceneColor->extent.width, sceneColor->extent.height, 1}};
  vkCmdCopyImage(command, sceneColor->image, kCopySource, refraction.colorSnapshot, kCopyDestination, 1, &region);
  const uint32_t enabled = 1u;
  vkCmdUpdateBuffer(command, refraction.availability, 0, sizeof(enabled), &enabled);

  const std::array end{
      imageBarrier(sceneColor->image, kCopySource, kReadOnly, kCopies, VK_ACCESS_2_TRANSFER_READ_BIT,
                   kAllCommands, kMemoryReadWrite),
      imageBarrier(refraction.colorSnapshot, kCopyDestination, kReadOnly, kCopies, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   kFragment, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)};
  const auto availability = availabilityBarrier(refraction.availability, false);
  const VkDependencyInfo after{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &availability,
      .imageMemoryBarrierCount = static_cast<uint32_t>(end.size()), .pImageMemoryBarriers = end.data()};
  vkCmdPipelineBarrier2(command, &after);
}

} // namespace

void initializeSceneRefractionInputs(VkCommandBuffer command, const FrameRecordParams& frame) {
  const auto& refraction = frame.runtime.sceneRefraction;
  if (!refraction.availability)
    return;

  vkCmdFillBuffer(command, refraction.availability, 0, kAvailabilityBytes, 0);
  const bool snapshot = refraction.colorSnapshot != VK_NULL_HANDLE;
  const auto availability = availabilityBarrier(refraction.availability, snapshot);
  const auto color = imageBarrier(refraction.colorSnapshot, VK_IMAGE_LAYOUT_UNDEFINED, kReadOnly,
      VK_PIPELINE_STAGE_2_NONE, 0, kFragment, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &availability,
      .imageMemoryBarrierCount = snapshot ? 1u : 0u, .pImageMemoryBarriers = snapshot ? &color : nullptr};
  vkCmdPipelineBarrier2(command, &dependency);
}

void registerSceneRefractionSnapshotPass(RenderGraphBuilder& graph) {
  graph.addPass(RenderPassId::SceneRefractionSnapshot, {RenderPassId::Lighting, RenderPassId::ScreenReflections},
                recordSceneRefractionSnapshot);
  graph.setPassReadiness(RenderPassId::SceneRefractionSnapshot, [](const FrameRecordParams& frame) {
    return frame.runtime.sceneRefraction.colorSnapshot ? renderPassReady() : renderPassNotNeeded();
  });
  graph.setPassResourceAccess(RenderPassId::SceneRefractionSnapshot, {RenderResourceId::SceneColor}, {}, {});
}

} // namespace container::renderer
