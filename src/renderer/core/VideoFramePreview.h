#pragma once

#include "Container/utility/AllocationManager.h"

#include <imgui_impl_vulkan.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>

namespace container::renderer {

inline constexpr VkImageSubresourceRange previewRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

struct VideoPreviewSlot {
  VkDevice device{};
  VmaAllocator allocator{};
  VkImage image{};
  VmaAllocation allocation{};
  VkImageView view{};
  VkDescriptorSet descriptor{};
  std::optional<gpu::StagingBuffer> staging;
  VkFormat format{};
  VkExtent2D extent{};
  VkDeviceSize allocationBytes{};
  uint64_t uploadedSerial{}, pendingSerial{};

  ~VideoPreviewSlot() {
    if (descriptor) ImGui_ImplVulkan_RemoveTexture(descriptor);
    if (view) vkDestroyImageView(device, view, nullptr);
    if (image) vmaDestroyImage(allocator, image, allocation);
  }

  void initialize(VkDevice owner, gpu::VulkanMemoryManager& memory, VkFormat pixelFormat,
                  VkExtent2D size, VkDeviceSize bytes) {
    device = owner;
    allocator = memory.allocator();
    format = pixelFormat;
    extent = size;
    staging.emplace(memory, bytes);
    const VkImageCreateInfo imageInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {extent.width, extent.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    const VmaAllocationCreateInfo memoryInfo{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VmaAllocationInfo imageAllocation{};
    if (vmaCreateImage(allocator, &imageInfo, &memoryInfo, &image, &allocation, &imageAllocation) != VK_SUCCESS)
      throw std::runtime_error("Could not allocate the video image.");
    allocationBytes = imageAllocation.size + staging->buffer().allocation_info.size;
    const VkImageViewCreateInfo viewInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .subresourceRange = previewRange,
    };
    if (vkCreateImageView(device, &viewInfo, nullptr, &view) != VK_SUCCESS)
      throw std::runtime_error("Could not create the video image view.");
    descriptor = ImGui_ImplVulkan_AddTexture(view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!descriptor) throw std::runtime_error("Could not allocate the video image descriptor.");
  }

  void recordUpload(VkCommandBuffer command) const {
    VkImageMemoryBarrier2 barrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = uploadedSerial ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_2_NONE,
        .srcAccessMask = uploadedSerial ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : VK_ACCESS_2_NONE,
        .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .oldLayout = uploadedSerial ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = previewRange,
    };
    const VkDependencyInfo dependency{
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &barrier,
    };
    vkCmdPipelineBarrier2(command, &dependency);
    const VkBufferImageCopy copy{
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {extent.width, extent.height, 1},
    };
    vkCmdCopyBufferToImage(command, staging->buffer().buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier2(command, &dependency);
  }
};

// A frame slot can be reused after its submission fence retires. Only this
// slot's descriptor is used by submissions recorded for that slot.
inline void stageVideoPreview(std::unique_ptr<VideoPreviewSlot>& slot, VkDevice device,
                              gpu::VulkanMemoryManager& memory, VkFormat format,
                              VkExtent2D extent, std::span<const std::uint8_t> pixels,
                              std::uint64_t serial) {
  if (!slot || slot->format != format || slot->extent.width != extent.width || slot->extent.height != extent.height) {
    slot.reset();
    auto replacement = std::make_unique<VideoPreviewSlot>();
    replacement->initialize(device, memory, format, extent, pixels.size());
    slot = std::move(replacement);
  }
  if (slot->uploadedSerial != serial) {
    slot->staging->upload(std::as_bytes(pixels));
    slot->pendingSerial = serial;
  }
}

} // namespace container::renderer
