#include "Container/renderer/core/RendererFrontend.h"

#include "Container/app/AppConfig.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/SwapChainManager.h"

#include <imgui_impl_vulkan.h>

#include <algorithm>
#include <span>
#include <stdexcept>
#include <utility>

namespace container::renderer {
namespace {

constexpr VkDeviceSize maxVideoPreviewBytes = 512ull * 1024 * 1024;
constexpr VkImageSubresourceRange previewRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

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
    if (vmaCreateImage(allocator, &imageInfo, &memoryInfo, &image, &allocation, nullptr) != VK_SUCCESS)
      throw std::runtime_error("Could not allocate the video image.");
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

} // namespace

struct RendererFrontend::VideoReviewState {
  video::VideoPlayback playback;
  std::vector<std::unique_ptr<VideoPreviewSlot>> slots;
  bool retireRequested{};
};

void RendererFrontend::retireVideoReviewResources() {
  // The caller has retired every frame that can sample these descriptors.
  if (videoReview_) videoReview_->slots.clear();
}

void RendererFrontend::drawLocalVideoReview() {
  if (!subs_.guiManager) return;
  auto& gui = *subs_.guiManager;
  const bool visible = gui.videoPlayerVisible();
  if (!visible) {
    const auto request = gui.consumeVideoPlayerRequest();
    if (videoReview_ && request && request->action == ui::VideoPlayerAction::Close)
      videoReview_->playback.close();
  }
  if (videoReview_ && (videoReview_->retireRequested || !visible)) {
    if (std::ranges::any_of(videoReview_->slots, [](const auto& slot) { return slot != nullptr; }))
      subs_.frameSyncManager->waitForAllFrames();
    retireVideoReviewResources();
    videoReview_->retireRequested = false;
  }
  if (!visible) return;

  ui::VideoPlayerView view;
  if (!video::VideoDecoder::backendAvailable()) {
    view.status = video::PlaybackStatus::Unavailable;
    view.message = "Enable the optional FFmpeg decoder to open local video files.";
  } else if (videoReview_) {
    auto& state = *videoReview_;
    const auto snapshot = state.playback.snapshot();
    view.status = snapshot.status;
    view.path = snapshot.path;
    view.description = snapshot.description;
    view.requestedPts = snapshot.requestedPts;
    view.message = snapshot.message;
    if (state.slots.empty())
      state.slots.resize(svc_.config.maxFramesInFlight);
    auto& slot = state.slots.at(frame_.currentFrame);
    if (slot) slot->pendingSerial = 0;
    if (const auto& frame = snapshot.frame) {
      try {
        const auto format = svc_.swapChainManager.needsShaderSrgbEncoding()
            ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8B8A8_SRGB;
        const auto bytes = static_cast<VkDeviceSize>(frame->rgba.size());
        if (bytes > maxVideoPreviewBytes / state.slots.size() / 2)
          throw std::runtime_error("The video resolution exceeds the preview upload budget.");
        if (!slot || slot->format != format || slot->extent.width != frame->width ||
            slot->extent.height != frame->height) {
          // Each submitted frame samples only its own slot. Its prior fence
          // retired before this frame's editor draw began.
          slot.reset();
          auto replacement = std::make_unique<VideoPreviewSlot>();
          replacement->initialize(svc_.ctx.deviceWrapper->device(), *svc_.allocationManager.memoryManager(),
                                  format, {frame->width, frame->height}, bytes);
          slot = std::move(replacement);
        }
        if (slot->uploadedSerial != snapshot.frameSerial) {
          slot->staging->upload(std::as_bytes(std::span(frame->rgba)));
          slot->pendingSerial = snapshot.frameSerial;
        }
        view.textureId = reinterpret_cast<ImTextureID>(slot->descriptor);
        view.currentPts = frame->pts;
        view.frameWidth = frame->width;
        view.frameHeight = frame->height;
        view.frameRotationDegrees = frame->rotationDegrees;
      } catch (const std::exception& error) {
        view.status = video::PlaybackStatus::Failed;
        view.message = error.what();
      }
    } else {
      slot.reset();
    }
  }
  gui.setVideoPlayerView(std::move(view));
  gui.drawVideoPlayer();

  const auto request = gui.consumeVideoPlayerRequest();
  if (!request || !video::VideoDecoder::backendAvailable()) return;
  if (!videoReview_) {
    if (request->action != ui::VideoPlayerAction::Open) return;
    videoReview_ = std::make_shared<VideoReviewState>();
  }
  auto& state = *videoReview_;
  switch (request->action) {
    case ui::VideoPlayerAction::Open: state.playback.open(request->path); break;
    case ui::VideoPlayerAction::TogglePlayback: state.playback.togglePlayback(); break;
    case ui::VideoPlayerAction::StepForward: state.playback.stepForward(); break;
    case ui::VideoPlayerAction::SeekPts: state.playback.seek(request->pts); break;
    case ui::VideoPlayerAction::Close:
      state.playback.close();
      state.retireRequested = true;
      break;
  }
}

void RendererFrontend::attachVideoReviewUpload(FrameRecordParams& params) {
  if (!videoReview_ || params.runtime.frameSlot >= videoReview_->slots.size()) return;
  const auto* slot = videoReview_->slots[params.runtime.frameSlot].get();
  if (!slot || !slot->pendingSerial) return;
  auto previous = std::move(params.lifecycle.afterCommandBufferBegin);
  params.lifecycle.afterCommandBufferBegin =
      [slot, previous = std::move(previous)](VkCommandBuffer command, const FrameRecordParams& frame) {
        if (previous) previous(command, frame);
        slot->recordUpload(command);
      };
}

void RendererFrontend::commitVideoReviewUpload() {
  if (!videoReview_ || frame_.currentFrame >= videoReview_->slots.size()) return;
  auto& slot = videoReview_->slots[frame_.currentFrame];
  if (slot && slot->pendingSerial)
    slot->uploadedSerial = std::exchange(slot->pendingSerial, 0);
}

} // namespace container::renderer
