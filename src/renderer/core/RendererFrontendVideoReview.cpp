#include "Container/renderer/core/RendererFrontend.h"

#include "VideoFramePreview.h"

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
        stageVideoPreview(slot, svc_.ctx.deviceWrapper->device(), *svc_.allocationManager.memoryManager(),
                          format, {frame->width, frame->height}, frame->rgba, snapshot.frameSerial);
        view.textureId = reinterpret_cast<ImTextureID>(slot->descriptor);
        view.currentPts = frame->pts;
        view.frameWidth = frame->width;
        view.frameHeight = frame->height;
        view.frameRotationDegrees = frame->rotationDegrees;
        view.frameDisplayAspectRatio = frame->displayAspectRatio;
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
