#include "Container/renderer/core/RendererFrontend.h"

#include "VideoFramePreview.h"

#include "Container/app/AppConfig.h"
#include "Container/media/LiveCameraFeeds.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/SwapChainManager.h"

#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <format>
#include <utility>

namespace container::renderer {
namespace {

constexpr char windowName[] = "Live cameras";

void drawFeedStatus(const video::CameraFeedSnapshot& feed) {
  if (feed.ageMs && feed.stale) {
    ImGui::TextColored({1.0f, 0.74f, 0.37f, 1.0f}, "Stale  %.1f s old", *feed.ageMs / 1000.0);
  } else if (feed.ageMs) {
    ImGui::TextColored({0.52f, 0.84f, 0.69f, 1.0f}, "Live  %.0f ms", *feed.ageMs);
  }
  if (feed.state != video::CameraFeedState::Live) {
    const auto state = cameraFeedStateName(feed.state);
    ImGui::TextDisabled("%.*s", static_cast<int>(state.size()), state.data());
  }
  if (!feed.detail.empty()) ImGui::TextWrapped("%s", feed.detail.c_str());
}

void drawFeedDetails(const video::CameraFeedSnapshot& feed) {
  if (const auto& frame = feed.frame) {
    ImGui::TextDisabled("%u × %u  ·  %s", frame->width, frame->height,
                        feed.source == video::CameraFeedSource::Rtsp ? "RTSP / TCP" : "ROS 2 RGB");
  }
  if (!ImGui::CollapsingHeader("Timing and calibration")) return;
  ImGui::Text("Frames  %llu  ·  Unseen  %llu", static_cast<unsigned long long>(feed.frames),
              static_cast<unsigned long long>(feed.previewDrops));
  ImGui::Text("Generation  %llu  ·  Reconnects  %llu", static_cast<unsigned long long>(feed.generation),
              static_cast<unsigned long long>(feed.reconnects));
  if (feed.acquisitionClockSteps)
    ImGui::Text("Acquisition clock steps  %llu", static_cast<unsigned long long>(feed.acquisitionClockSteps));
  if (feed.sourceDrops) ImGui::Text("Source drops  %llu", static_cast<unsigned long long>(*feed.sourceDrops));
  else ImGui::TextDisabled("Source drop count unavailable");
  if (const auto& frame = feed.frame) {
    if (frame->pts && frame->timeBase) {
      ImGui::TextWrapped("PTS  %lld  ·  %d/%d s per tick", static_cast<long long>(*frame->pts),
                         frame->timeBase->numerator, frame->timeBase->denominator);
    } else ImGui::TextDisabled("Stream PTS unavailable");
    if (frame->acquisition) {
      ImGui::TextWrapped("%s  %lld ns", frame->acquisition->clock == video::CameraAcquisitionTime::Clock::Ros ? "ROS acquisition" : "RTCP sender time",
                         static_cast<long long>(frame->acquisition->nanoseconds));
    } else ImGui::TextDisabled("Device acquisition time unavailable");
    const auto received = std::chrono::duration_cast<std::chrono::nanoseconds>(frame->receivedWall.time_since_epoch()).count();
    ImGui::TextWrapped("Host receive  %lld ns UTC", static_cast<long long>(received));
    if (frame->adapterReceiveUnixNs)
      ImGui::TextWrapped("Adapter receive  %llu ns UTC", static_cast<unsigned long long>(*frame->adapterReceiveUnixNs));
    if (!frame->opticalFrame.empty()) ImGui::TextWrapped("Optical frame  %s", frame->opticalFrame.c_str());
    if (!frame->calibrationId.empty()) ImGui::TextWrapped("Calibration  %s", frame->calibrationId.c_str());
  }
}

} // namespace

struct RendererFrontend::LiveCamerasState {
  explicit LiveCamerasState(const video::CameraFeedConfiguration& config)
      : cameras(config), presented(config.feeds.size()) {}

  video::LiveCameraFeeds cameras;
  std::vector<std::vector<std::unique_ptr<VideoPreviewSlot>>> frameSlots;
  std::vector<std::uint64_t> presented;
};

void RendererFrontend::retireLiveCameraResources() {
  // The caller retired all submissions before resetting the ImGui backend.
  if (liveCameras_) liveCameras_->frameSlots.clear();
}

void RendererFrontend::drawLiveCameras() {
  auto* gui = subs_.guiManager.get();
  if (!gui) return;
  if (svc_.config.liveCameras && !liveCameras_) {
    liveCameras_ = std::make_shared<LiveCamerasState>(*svc_.config.liveCameras);
    gui->setLiveCamerasVisible(true);
  }
  const bool isVisible = gui->liveCamerasVisible();
  if (liveCameras_ && !liveCameras_->frameSlots.empty()) {
    auto& slots = liveCameras_->frameSlots.at(frame_.currentFrame);
    // The slot fence has already retired. Other slots remain alive until
    // their respective fences are waited on in later draw calls.
    if (!isVisible) slots.clear();
    else for (const auto& slot : slots) if (slot) slot->pendingSerial = 0;
  }
  if (!isVisible) return;

  if (const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
      settings && settings->DockId && ImGui::DockBuilderGetNode(settings->DockId))
    ImGui::SetNextWindowDockID(settings->DockId, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({540.0f, 630.0f}, ImGuiCond_FirstUseEver);
  if (gui->consumeLiveCamerasFocus()) ImGui::SetNextWindowFocus();
  bool opened = true;
  if (ImGui::Begin(windowName, &opened)) {
    if (!liveCameras_) {
      ImGui::TextWrapped("Launch the editor with --live-cameras and a local camera configuration.");
    } else {
      auto& state = *liveCameras_;
      const auto feeds = state.cameras.snapshots();
      if (state.frameSlots.empty()) state.frameSlots.resize(svc_.config.maxFramesInFlight);
      auto& slots = state.frameSlots.at(frame_.currentFrame);
      slots.resize(feeds.size());
      const auto format = svc_.swapChainManager.needsShaderSrgbEncoding()
          ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8B8A8_SRGB;
      const auto dpi = ImGui::GetStyle().FontScaleDpi;
      const int columns = feeds.size() > 1 && ImGui::GetContentRegionAvail().x > 700.0f * dpi ? 2 : 1;
      if (ImGui::BeginTable("Camera feeds", columns, ImGuiTableFlags_SizingStretchSame)) {
        for (std::size_t index = 0; index < feeds.size(); ++index) {
          const auto& feed = feeds[index];
          ImGui::TableNextColumn();
          ImGui::PushID(static_cast<int>(index));
          ImGui::SeparatorText(std::format("{} / {}", feed.robotId, feed.cameraId).c_str());
          drawFeedStatus(feed);
          if (const auto& frame = feed.frame) {
            try {
              auto& slot = slots[index];
              stageVideoPreview(slot, svc_.ctx.deviceWrapper->device(), *svc_.allocationManager.memoryManager(),
                                format, {frame->previewWidth, frame->previewHeight}, frame->rgba, frame->serial);
              const float width = std::min(ImGui::GetContentRegionAvail().x, 500.0f * dpi);
              if (width > 0) {
                ImGui::Image(reinterpret_cast<ImTextureID>(slot->descriptor),
                             {width, width * frame->previewHeight / frame->previewWidth});
              }
            } catch (const std::exception&) {
              ImGui::TextWrapped("The preview could not upload this camera frame.");
            }
          }
          drawFeedDetails(feed);
          ImGui::Spacing();
          ImGui::PopID();
        }
        ImGui::EndTable();
      }
    }
  }
  ImGui::End();
  if (!opened) gui->setLiveCamerasVisible(false);
}

void RendererFrontend::attachLiveCameraUploads(FrameRecordParams& params) {
  if (!liveCameras_ || params.runtime.frameSlot >= liveCameras_->frameSlots.size()) return;
  const auto* slots = &liveCameras_->frameSlots[params.runtime.frameSlot];
  if (std::ranges::none_of(*slots, [](const auto& slot) { return slot && slot->pendingSerial; })) return;
  auto previous = std::move(params.lifecycle.afterCommandBufferBegin);
  params.lifecycle.afterCommandBufferBegin =
      [slots, previous = std::move(previous)](VkCommandBuffer command, const FrameRecordParams& frame) {
        if (previous) previous(command, frame);
        for (const auto& slot : *slots) if (slot && slot->pendingSerial) slot->recordUpload(command);
      };
}

void RendererFrontend::commitLiveCameraUploads() {
  if (!liveCameras_ || frame_.currentFrame >= liveCameras_->frameSlots.size()) return;
  auto& state = *liveCameras_;
  const auto& slots = state.frameSlots[frame_.currentFrame];
  for (std::size_t index = 0; index < slots.size(); ++index) {
    const auto& slot = slots[index];
    if (!slot || !slot->pendingSerial) continue;
    slot->uploadedSerial = std::exchange(slot->pendingSerial, 0);
    state.cameras.acknowledge(index, slot->uploadedSerial);
    state.presented[index] = slot->uploadedSerial;
  }
}

void RendererFrontend::appendLiveCameraTelemetry(nlohmann::json& json) const {
  if (!liveCameras_) return;
  auto feeds = nlohmann::json::array();
  const auto snapshots = liveCameras_->cameras.snapshots();
  for (std::size_t index = 0; index < snapshots.size(); ++index) {
    auto row = video::cameraFeedTelemetry(snapshots[index]);
    row["presentedSerial"] = liveCameras_->presented[index];
    feeds.push_back(std::move(row));
  }
  json["liveCameras"] = std::move(feeds);
}

} // namespace container::renderer
