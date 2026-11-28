#include "Container/renderer/core/RendererFrontend.h"

#include "Container/app/AppConfig.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/robotics/LiveRobotSensors.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/SwapChainManager.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_impl_vulkan.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <future>
#include <numbers>
#include <span>
#include <stdexcept>

namespace container::renderer {
namespace {

using Frame = robotics::LiveRobotSensorFrame;
using Clock = std::chrono::steady_clock;
using FileTime = std::filesystem::file_time_type;
using namespace std::chrono_literals;

constexpr auto pollInterval = 125ms;
constexpr auto lateAfter = 1500ms;

ImVec4 sensorColor(uint32_t rgb, bool linearOutput) {
  const auto channel = [rgb, linearOutput](unsigned shift) {
    const float value = float((rgb >> shift) & 0xffu) / 255.f;
    if (!linearOutput)
      return value;
    return value <= .04045f ? value / 12.92f : std::pow((value + .055f) / 1.055f, 2.4f);
  };
  return {channel(16), channel(8), channel(0), 1.f};
}

struct SnapshotRead {
  std::optional<FileTime> time;
  std::shared_ptr<const Frame> frame;
  std::string error;
};

SnapshotRead readSnapshot(const std::filesystem::path& path, std::optional<FileTime> previous) {
  std::error_code error;
  const auto modified = std::filesystem::last_write_time(path, error);
  if (error == std::errc::no_such_file_or_directory)
    return {};
  if (error)
    return {{}, {}, error.message()};
  if (modified == previous)
    return {modified, {}, {}};
  try {
    auto frame = std::make_shared<Frame>(robotics::readLiveRobotSensorFrame(path));
    if (std::filesystem::last_write_time(path, error) != modified || error)
      return {previous, {}, {}};
    return {modified, std::move(frame), {}};
  } catch (const std::exception& issue) {
    return {modified, {}, issue.what()};
  }
}

bool matchesModel(const BimManager* model, const Frame& frame) {
  const auto* labels = model && model->hasScene() ? model->sensorLabels() : nullptr;
  if (!labels || !labels->sceneSource || !labels->metersPerRendererUnit)
    return false;
  const auto& source = *labels->sceneSource;
  const double actualScale = source.metersPerUnscaledRendererUnit;
  const double expectedScale = frame.sceneSource.metersPerUnscaledRendererUnit;
  return source.layers == frame.sceneSource.layers &&
         std::abs(actualScale - expectedScale) <= 1e-6 * std::max(actualScale, expectedScale);
}

float sensorPanelWidth() {
  const auto scale = ImGui::GetStyle().FontScaleDpi;
  const auto width = ImGui::GetMainViewport()->WorkSize.x;
  return std::min(std::clamp(width * .32f, 290.f * scale, 395.f * scale), width * .47f);
}

float depthLimit(const Frame& frame, float manualLimit) {
  const auto far = static_cast<float>(frame.farMeters);
  const auto near = std::nextafter(static_cast<float>(frame.nearMeters), far);
  return manualLimit > 0.f ? std::clamp(manualLimit, near, far) : far;
}

void drawSensorImage(VkDescriptorSet descriptor, const Frame& frame, bool depth, float width, float maxHeight) {
  const auto border = ImGui::GetStyle().ImageBorderSize;
  const auto aspect = float(frame.width) / float(frame.height);
  const auto available = std::max(1.f, std::min(width - 2.f * border, maxHeight * aspect));
  const auto height = available / aspect;
  if (const auto extra = width - available - 2.f * border; extra > 0.f)
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + extra * .5f);
  ImGui::Image(reinterpret_cast<ImTextureID>(descriptor), {available, height});
  if (!ImGui::IsItemHovered())
    return;
  const auto start = ImGui::GetItemRectMin(), mouse = ImGui::GetMousePos();
  const ImVec2 pixelOffset{mouse.x - start.x - border, mouse.y - start.y - border};
  if (pixelOffset.x < 0.f || pixelOffset.x >= available || pixelOffset.y < 0.f || pixelOffset.y >= height)
    return;
  const auto x = std::min(frame.width - 1, uint32_t(pixelOffset.x * frame.width / available));
  const auto y = std::min(frame.height - 1, uint32_t(pixelOffset.y * frame.height / height));
  const auto index = size_t(y) * frame.width + x;
  const float value = frame.depthMeters[index];
  if (!std::isfinite(value)) {
    ImGui::SetTooltip("No surface return");
  } else if (depth) {
    ImGui::SetTooltip("%.2f m", value);
  } else {
    const auto* rgb = frame.rgbRgba.data() + index * 4;
    ImGui::SetTooltip("RGB %u, %u, %u", unsigned(rgb[0]), unsigned(rgb[1]), unsigned(rgb[2]));
  }
}

void drawDepthLegend(const Frame& frame, float uploadedRange, bool linearOutput) {
  const double far = uploadedRange > frame.nearMeters ? std::min<double>(uploadedRange, frame.farMeters)
                                                      : frame.farMeters;
  char nearLabel[64], farLabel[64];
  std::snprintf(nearLabel, sizeof nearLabel, "%.2f m", frame.nearMeters);
  std::snprintf(farLabel, sizeof farLabel, "%.2f m%s", far, far < frame.farMeters ? "+" : "");
  const auto start = ImGui::GetCursorScreenPos();
  const float width = ImGui::GetContentRegionAvail().x;
  const float nearWidth = ImGui::CalcTextSize(nearLabel).x;
  const float farWidth = ImGui::CalcTextSize(farLabel).x;
  const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
  const auto available = width - nearWidth - farWidth - 2.f * gap;
  if (available < ImGui::GetFontSize()) {
    ImGui::TextDisabled("%s to %s", nearLabel, farLabel);
    return;
  }
  const float rowHeight = ImGui::GetTextLineHeight();
  const float height = ImGui::GetFontSize() * .4f;
  const ImVec2 ramp{start.x + nearWidth + gap, start.y + (rowHeight - height) * .5f};
  const auto& palette = robotics::liveRobotDepthPalette;
  const float segment = available / float(palette.size() - 1);
  const auto color = [linearOutput](const auto& stop) {
    const auto rgb = (uint32_t(stop[0]) << 16) | (uint32_t(stop[1]) << 8) | uint32_t(stop[2]);
    return ImGui::ColorConvertFloat4ToU32(sensorColor(rgb, linearOutput));
  };
  auto* draw = ImGui::GetWindowDrawList();
  const auto labelColor = ImGui::GetColorU32(ImGuiCol_TextDisabled);
  draw->AddText(start, labelColor, nearLabel);
  for (size_t i = 0; i + 1 < palette.size(); ++i) {
    const ImU32 left = color(palette[palette.size() - 1 - i]);
    const ImU32 right = color(palette[palette.size() - 2 - i]);
    draw->AddRectFilledMultiColor({ramp.x + float(i) * segment, ramp.y},
                                 {ramp.x + float(i + 1) * segment, ramp.y + height},
                                 left, right, right, left);
  }
  draw->AddText({start.x + width - farWidth, start.y}, labelColor, farLabel);
  ImGui::Dummy({width, rowHeight});
}

void drawFeedHeader(const Frame* frame, bool paused, bool stale, bool failed, bool linearOutput) {
  const char* status = failed ? "Feed issue" : !frame ? "Waiting" : paused ? "Paused" : stale ? "Stale" : "Live";
  const auto color = sensorColor((failed || (frame && (stale || paused))) ? 0xF2BC7B : frame ? 0x79D4B8 : 0x8BB9F6,
                                 linearOutput);
  const auto width = ImGui::GetContentRegionAvail().x;
  const auto gap = ImGui::GetStyle().ItemSpacing.x;
  ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.18f);
  ImGui::TextUnformatted("Robot Sensors");
  const float titleWidth = ImGui::GetItemRectSize().x;
  ImGui::PopFont();
  const float statusWidth = ImGui::CalcTextSize(status).x;
  if (titleWidth + statusWidth + gap <= width) {
    ImGui::SameLine();
    const float extra = std::max(0.f, ImGui::GetContentRegionAvail().x - statusWidth);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + extra);
  }
  ImGui::TextColored(color, "%s", status);
  if (frame && ImGui::IsItemHovered()) {
    if (paused)
      ImGui::SetTooltip("%s", stale ? "View paused. The sensor feed has stopped updating." :
                                     "View paused on the displayed frame.");
    else if (stale)
      ImGui::SetTooltip("The latest sensor frame is still shown.");
  }
  if (!frame)
    return;
  char clockLabel[64];
  std::snprintf(clockLabel, sizeof clockLabel, "%.2f s", double(frame->tick) / frame->ticksPerSecond);
  const float robotWidth = ImGui::CalcTextSize(frame->robotId.c_str()).x;
  const float clockWidth = ImGui::CalcTextSize(clockLabel).x;
  ImGui::TextWrapped("%s", frame->robotId.c_str());
  if (robotWidth + clockWidth + gap <= width) {
    ImGui::SameLine();
    const float extra = std::max(0.f, ImGui::GetContentRegionAvail().x - clockWidth);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + extra);
  }
  ImGui::TextDisabled("%s", clockLabel);
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("Simulation tick %llu", static_cast<unsigned long long>(frame->tick));
}

void drawMotion(const Frame& frame) {
  const auto& position = frame.positionMeters;
  const double degrees = 180.0 / std::numbers::pi;
  ImGui::TextDisabled("Position");
  ImGui::SameLine();
  ImGui::Text("%.2f, %.2f, %.2f m", position[0], position[1], position[2]);
  if (ImGui::BeginTable("Motion values", 3, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV)) {
    const auto metric = [](const char* label, const char* format, double value) {
      ImGui::TableNextColumn();
      ImGui::TextDisabled("%s", label);
      ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.12f);
      ImGui::Text(format, value);
      ImGui::PopFont();
    };
    metric("Heading", "%.1f deg", frame.yawRadians * degrees);
    metric("Speed", "%.2f m/s", frame.linearMetersPerSecond);
    metric("Turn rate", "%.1f deg/s", frame.angularRadiansPerSecond * degrees);
    ImGui::EndTable();
  }
}

void drawLidar(const Frame& frame, bool compact, bool linearOutput) {
  if (frame.lidarRangesMeters.empty()) {
    ImGui::TextDisabled("No scan on this camera tick");
    return;
  }
  const ImVec2 start = ImGui::GetCursorScreenPos();
  const float width = ImGui::GetContentRegionAvail().x;
  const float lineHeight = ImGui::GetTextLineHeight();
  const float height = lineHeight * (compact ? 4.2f : 4.8f);
  if (width <= 0.f)
    return;
  const ImVec2 end{start.x + width, start.y + height};
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(start, end, ImGui::GetColorU32(ImGuiCol_FrameBg), ImGui::GetStyle().FrameRounding);
  const float radius = std::min(height * .40f, width * .2f);
  const auto padding = ImGui::GetStyle().FramePadding;
  const bool roomForSummary = width >= 2.f * radius + ImGui::CalcTextSize("Nearest 00.00 m").x + 4.f * padding.x;
  const float plotX = roomForSummary ? start.x + width - radius - padding.x * 2.f : start.x + width * .5f;
  const ImVec2 center{plotX, start.y + height * .5f};
  constexpr float range = 5.f;
  const auto returnColor = ImGui::ColorConvertFloat4ToU32(sensorColor(0x79D4B8, linearOutput));
  const float scale = ImGui::GetStyle().FontScaleDpi;
  draw->AddCircle(center, radius, ImGui::GetColorU32(ImGuiCol_TextDisabled));
  draw->AddCircle(center, radius * .5f, ImGui::GetColorU32(ImGuiCol_Border));
  draw->AddLine({center.x, center.y - radius}, {center.x, center.y + radius}, ImGui::GetColorU32(ImGuiCol_Border));
  float nearest = range;
  size_t hits = 0;
  for (size_t index = 0; index < frame.lidarRangesMeters.size(); ++index) {
    const auto metres = frame.lidarRangesMeters[index];
    if (!std::isfinite(metres))
      continue;
    nearest = hits++ == 0 ? metres : std::min(nearest, metres);
    if (metres > range)
      continue;
    const double angle = frame.lidarAngleMinRadians + double(index) * frame.lidarAngleIncrementRadians;
    const auto distance = metres / range * radius;
    draw->AddCircleFilled({center.x - distance * float(std::sin(angle)),
                           center.y - distance * float(std::cos(angle))}, 1.6f * scale, returnColor);
  }
  draw->AddTriangleFilled({center.x, center.y - 5.f * scale}, {center.x - 4.f * scale, center.y + 3.f * scale},
                          {center.x + 4.f * scale, center.y + 3.f * scale}, ImGui::GetColorU32(ImGuiCol_Text));
  const ImVec2 summary{start.x + padding.x, start.y + padding.y};
  const auto muted = ImGui::GetColorU32(ImGuiCol_TextDisabled);
  if (roomForSummary) {
    char returns[64], distance[64];
    std::snprintf(returns, sizeof returns, "%zu / %zu returns", hits, frame.lidarRangesMeters.size());
    if (hits)
      std::snprintf(distance, sizeof distance, "Nearest %.2f m", nearest);
    draw->AddText(summary, ImGui::GetColorU32(ImGuiCol_Text), hits ? distance : "No surface returns");
    draw->AddText({summary.x, summary.y + lineHeight * 1.22f}, muted, returns);
    draw->AddText({summary.x, summary.y + lineHeight * 2.44f}, muted, "Plot radius 5 m");
  }
  ImGui::Dummy({width, height});
  if (!roomForSummary) {
    ImGui::TextDisabled("%zu / %zu returns  |  5 m radius", hits, frame.lidarRangesMeters.size());
    if (hits)
      ImGui::Text("Nearest %.2f m", nearest);
  }
}

} // namespace

struct RendererFrontend::LiveRobotSensorState {
  std::future<SnapshotRead> read;
  std::optional<FileTime> watched;
  Clock::time_point pollAgain{};
  Clock::time_point uploadAgain{};
  std::shared_ptr<const Frame> latest, shown;
  std::array<VkDescriptorSet, 2> descriptors{};
  std::array<material::TextureResource, 2> textures{};
  std::shared_ptr<const gpu::AllocationManager::TextureAllocationLease> lease;
  std::optional<Clock::time_point> latestAt;
  std::string readError, uploadError;
  bool paused{false};
  bool overlay{true};
  int cameraMode{0};
  float manualDepthRange{};
  float uploadedDepthRange{};
  VkFormat uploadedFormat{VK_FORMAT_UNDEFINED};
  size_t missingPixels{};

  [[nodiscard]] bool stale(Clock::time_point now) const {
    return !latestAt || now - *latestAt > lateAfter;
  }
};

void RendererFrontend::retireLiveRobotPreviews() {
  if (!liveRobotSensors_)
    return;
  auto& state = *liveRobotSensors_;
  for (auto& descriptor : state.descriptors) {
    if (descriptor != VK_NULL_HANDLE)
      ImGui_ImplVulkan_RemoveTexture(descriptor);
    descriptor = VK_NULL_HANDLE;
  }
  state.textures = {};
  state.lease.reset();
}

void RendererFrontend::processLiveRobotSensors() {
  if (svc_.config.liveRobotSensorPath.empty() || !subs_.guiManager)
    return;
  if (!liveRobotSensors_)
    liveRobotSensors_ = std::make_shared<LiveRobotSensorState>();
  auto& state = *liveRobotSensors_;
  const auto now = Clock::now();
  if (state.descriptors[0] &&
      !svc_.allocationManager.textureImageMatches(state.textures[0]))
    retireLiveRobotPreviews();
  if (state.read.valid() && state.read.wait_for(0ms) == std::future_status::ready) {
    auto result = state.read.get();
    if (result.time != state.watched || !result.error.empty())
      state.readError = std::move(result.error);
    state.watched = result.time;
    if (result.frame && (!state.latest || result.frame->session != state.latest->session ||
                         result.frame->sequence > state.latest->sequence)) {
      const auto fileAge = FileTime::clock::now() - *result.time;
      state.latestAt = now - std::clamp(std::chrono::duration_cast<Clock::duration>(fileAge),
          Clock::duration::zero(), std::chrono::duration_cast<Clock::duration>(lateAfter * 2));
      state.latest = std::move(result.frame);
      state.readError.clear();
    }
  }
  if (!state.read.valid() && now >= state.pollAgain) {
    state.pollAgain = now + pollInterval;
    state.read = std::async(std::launch::async, readSnapshot, svc_.config.liveRobotSensorPath, state.watched);
  }

  const auto requested = state.paused && state.shown ? state.shown : state.latest;
  if (!requested)
    return;
  const auto requestedDepthRange = depthLimit(*requested, state.manualDepthRange);
  const auto format = svc_.swapChainManager.needsShaderSrgbEncoding()
      ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8B8A8_SRGB;
  if (now < state.uploadAgain ||
      (state.descriptors[0] && state.shown == requested && state.uploadedDepthRange == requestedDepthRange &&
       state.uploadedFormat == format))
    return;
  state.uploadAgain = now + pollInterval;
  std::array<VkDescriptorSet, 2> replacement{};
  std::array<material::TextureResource, 2> textures{};
  try {
    const auto rgb = robotics::liveRobotRgbPreviewRgba(*requested);
    const auto depth = robotics::liveRobotDepthRgba(*requested, requestedDepthRange);
    auto batch = svc_.allocationManager.beginTextureAllocationBatch();
    const std::array<std::span<const uint8_t>, 2> images{rgb, depth};
    for (size_t index = 0; index < images.size(); ++index) {
      textures[index] = svc_.allocationManager.createTextureFromRgbaPixels(
          index == 0 ? "Robot RGB" : "Robot depth", std::as_bytes(images[index]), requested->width,
          requested->height, format);
      replacement[index] = ImGui_ImplVulkan_AddTexture(textures[index].imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      if (!replacement[index])
        throw std::runtime_error("could not allocate an image descriptor");
    }
    auto lease = batch.commit();
    if (state.descriptors[0])
      subs_.frameSyncManager->waitForAllFrames();
    retireLiveRobotPreviews();
    state.descriptors = replacement;
    state.textures = std::move(textures);
    state.lease = std::move(lease);
    state.shown = requested;
    state.uploadedDepthRange = requestedDepthRange;
    state.uploadedFormat = format;
    state.missingPixels = static_cast<size_t>(std::ranges::count_if(requested->depthMeters,
        [](float value) { return !std::isfinite(value); }));
    state.uploadError.clear();
  } catch (const std::exception& issue) {
    for (const auto descriptor : replacement)
      if (descriptor) ImGui_ImplVulkan_RemoveTexture(descriptor);
    state.uploadError = issue.what();
  }
}

float RendererFrontend::liveRobotSidebarWidth() const {
  return svc_.config.liveRobotSensorPath.empty() ? 0.f : sensorPanelWidth();
}

void RendererFrontend::drawLiveRobotSensors(float sidebarWidth) {
  if (!liveRobotSensors_ || sidebarWidth <= 0.f)
    return;
  auto& state = *liveRobotSensors_;
  const auto* viewport = static_cast<ImGuiViewportP*>(ImGui::GetMainViewport());
  const ImRect work = viewport->GetBuildWorkRect();
  const float height = std::max(1.f, work.GetHeight());
  const auto& style = ImGui::GetStyle();
  const bool compact = height < 620.f * style.FontScaleDpi;
  const bool linearOutput = !svc_.swapChainManager.needsShaderSrgbEncoding();
  const ImVec2 origin{work.Max.x - sidebarWidth, work.Min.y};
  ImGui::SetNextWindowPos(origin, ImGuiCond_Always);
  ImGui::SetNextWindowSize({sidebarWidth, height}, ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                      {style.WindowPadding.x, style.WindowPadding.y * (compact ? .65f : 1.f)});
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {style.ItemSpacing.x, style.ItemSpacing.y * (compact ? .45f : .85f)});
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {style.FramePadding.x, style.FramePadding.y * .75f});
  ImGui::PushStyleVar(ImGuiStyleVar_SeparatorTextPadding,
                      {style.SeparatorTextPadding.x, style.SeparatorTextPadding.y * (compact ? .40f : .85f)});
  auto panelColor = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
  panelColor.w = 1.f;
  ImGui::PushStyleColor(ImGuiCol_WindowBg, panelColor);
  const bool visible = ImGui::Begin("Robot Sensors", nullptr, ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse);
  if (visible) {
    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 end{work.Max.x, work.Max.y};
    draw->PushClipRect(origin, end);
    draw->AddLine({origin.x + .5f, origin.y}, {origin.x + .5f, end.y}, ImGui::GetColorU32(ImGuiCol_Border));
    draw->PopClipRect();
    const auto* frame = state.shown.get();
    drawFeedHeader(frame, state.paused, state.stale(Clock::now()),
                   !state.readError.empty() || !state.uploadError.empty(), linearOutput);
    if (!frame) {
      ImGui::TextWrapped("Start the sensor publisher to see the camera and robot telemetry.");
    } else {
      ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(state.paused
          ? ImGuiCol_ButtonActive : ImGuiCol_Button));
      const bool togglePause = ImGui::Button(state.paused ? "Resume live" : "Pause view");
      ImGui::PopStyleColor();
      if (togglePause)
        state.paused = !state.paused;
      const float overlayWidth = ImGui::GetFrameHeight() + ImGui::CalcTextSize("Scene overlay").x +
                                 style.ItemInnerSpacing.x;
      const float actionEnd = ImGui::GetItemRectMax().x;
      const float contentEnd = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
      if (actionEnd + style.ItemSpacing.x + overlayWidth <= contentEnd)
        ImGui::SameLine();
      ImGui::Checkbox("Scene overlay", &state.overlay);
      if (!matchesModel(subs_.bimManager.get(), *frame)) {
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextColored(sensorColor(0xF2BC7B, linearOutput), "Sensor source differs from this BIM model");
        ImGui::PopTextWrapPos();
      }

      ImGui::SeparatorText("Simulated RGB-D");
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Camera colors sampled from simulated collision geometry");
      if (ImGui::BeginTabBar("##CameraMode", ImGuiTabBarFlags_FittingPolicyScroll)) {
        constexpr std::array modes{"Split", "RGB", "Depth"};
        for (int index = 0; index < int(modes.size()); ++index) {
          if (!ImGui::BeginTabItem(modes[size_t(index)]))
            continue;
          state.cameraMode = index;
          ImGui::EndTabItem();
        }
        if (state.cameraMode != 1 && ImGui::TabItemButton("Range", ImGuiTabItemFlags_Trailing))
          ImGui::OpenPopup("Depth display");
        if (ImGui::BeginPopup("Depth display")) {
          const auto far = static_cast<float>(frame->farMeters);
          const auto near = std::nextafter(static_cast<float>(frame->nearMeters), far);
          auto limit = depthLimit(*frame, state.manualDepthRange);
          ImGui::SetNextItemWidth(148.f * style.FontScaleDpi);
          if (ImGui::SliderFloat("Depth limit", &limit, near, far, "%.1f m",
                                 ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic))
            state.manualDepthRange = limit;
          if (ImGui::Button("Use calibrated range")) {
            state.manualDepthRange = 0.f;
            ImGui::CloseCurrentPopup();
          }
          ImGui::EndPopup();
        }
        ImGui::EndTabBar();
      }
      const bool imagesReady = state.descriptors[0] &&
                               svc_.allocationManager.textureImageMatches(state.textures[0]);
      const float maxImageHeight = height *
          (state.cameraMode == 0 ? (compact ? .17f : .24f) : (compact ? .26f : .34f));
      if (imagesReady && state.cameraMode == 0) {
        if (ImGui::BeginTable("Paired camera images", 2, ImGuiTableFlags_SizingStretchSame)) {
          ImGui::TableNextColumn();
          ImGui::TextUnformatted("RGB");
          drawSensorImage(state.descriptors[0], *frame, false, ImGui::GetContentRegionAvail().x, maxImageHeight);
          ImGui::TableNextColumn();
          ImGui::TextUnformatted("Depth");
          drawSensorImage(state.descriptors[1], *frame, true, ImGui::GetContentRegionAvail().x, maxImageHeight);
          ImGui::EndTable();
        }
      } else if (imagesReady) {
        const bool depth = state.cameraMode == 2;
        drawSensorImage(state.descriptors[depth ? 1 : 0], *frame, depth, ImGui::GetContentRegionAvail().x, maxImageHeight);
      }
      if (imagesReady && state.cameraMode != 2 && state.missingPixels != 0) {
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextDisabled("Checkerboard marks no surface return");
        ImGui::PopTextWrapPos();
      }
      if (state.cameraMode != 1 && imagesReady)
        drawDepthLegend(*frame, state.uploadedDepthRange, linearOutput);

      ImGui::SeparatorText("Motion");
      drawMotion(*frame);
      if (frame->contact) {
        ImGui::TextColored(sensorColor(0xF2BC7B, linearOutput), "Contact");
        ImGui::SameLine();
        ImGui::TextWrapped("%s", frame->contact->c_str());
      }
      ImGui::SeparatorText("LiDAR");
      drawLidar(*frame, compact, linearOutput);
    }
    if (!state.readError.empty())
      ImGui::TextWrapped("Sensor update unavailable: %s", state.readError.c_str());
    if (!state.uploadError.empty())
      ImGui::TextWrapped("Camera display unavailable: %s", state.uploadError.c_str());
  }
  ImGui::End();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(6);
}

void RendererFrontend::drawLiveRobotOverlay() {
  if (!liveRobotSensors_ || !liveRobotSensors_->overlay || !liveRobotSensors_->shown ||
      !subs_.guiManager->editorOverlaysEnabled())
    return;
  const auto& state = *liveRobotSensors_;
  const auto& frame = *state.shown;
  if ((!state.paused && state.stale(Clock::now())) || !matchesModel(subs_.bimManager.get(), frame))
    return;
  const auto& base = frame.positionMeters;
  const double displayedFar = std::min(frame.farMeters, std::max(3.0, frame.nearMeters * 1.1));
  const robotics::TwinSensorFrustum camera{frame.width, frame.height, frame.fx, frame.fy, frame.cx, frame.cy,
                                            frame.nearMeters, displayedFar, frame.worldFromCamera};
  drawLiveRobotPose({base[0], base[1], base[2]}, frame.yawRadians, &camera);
}

void RendererFrontend::appendLiveRobotTelemetry(nlohmann::json& json) const {
  if (!liveRobotSensors_)
    return;
  const auto& state = *liveRobotSensors_;
  nlohmann::json status{{"stale", state.stale(Clock::now())}, {"paused", state.paused},
                        {"imagesReady", bool(state.descriptors[0])}, {"readError", state.readError},
                        {"uploadError", state.uploadError}};
  if (state.shown) {
    const auto& frame = *state.shown;
    status.update({{"sourceMatched", matchesModel(subs_.bimManager.get(), frame)}, {"session", frame.session},
                   {"robotId", frame.robotId}, {"tick", frame.tick}, {"sequence", frame.sequence},
                   {"width", frame.width}, {"height", frame.height}, {"lidarBeams", frame.lidarRangesMeters.size()},
                   {"cameraMissingPixels", state.missingPixels},
                   {"positionMeters", frame.positionMeters}});
  }
  json["liveRobotSensors"] = std::move(status);
}

} // namespace container::renderer
