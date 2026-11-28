#include "Container/renderer/core/RendererFrontend.h"

#include "Container/app/AppConfig.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/robotics/LiveRobotSensors.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/GuiManager.h"

#include <imgui.h>
#include <imgui_impl_vulkan.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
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
constexpr ImVec4 liveColor{0.43f, 0.86f, 0.74f, 1.f};
constexpr ImVec4 warningColor{1.f, 0.72f, 0.40f, 1.f};
constexpr ImVec4 skyColor{0.55f, 0.73f, 1.f, 1.f};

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

void drawSensorImage(VkDescriptorSet descriptor, const Frame& frame, bool depth, float width) {
  const auto available = std::max(1.f, width);
  const auto height = available * float(frame.height) / float(frame.width);
  ImGui::Image(reinterpret_cast<ImTextureID>(descriptor), {available, height});
  if (!depth || !ImGui::IsItemHovered())
    return;
  const auto start = ImGui::GetItemRectMin(), mouse = ImGui::GetMousePos();
  const auto x = std::min(frame.width - 1, uint32_t(std::max(0.f, mouse.x - start.x) * frame.width / available));
  const auto y = std::min(frame.height - 1, uint32_t(std::max(0.f, mouse.y - start.y) * frame.height / height));
  const float value = frame.depthMeters[size_t(y) * frame.width + x];
  if (std::isfinite(value))
    ImGui::SetTooltip("%.2f m", value);
  else
    ImGui::SetTooltip("No depth return");
}

void drawLidar(const Frame& frame) {
  if (frame.lidarRangesMeters.empty()) {
    ImGui::TextDisabled("No scan on this camera tick");
    return;
  }
  const ImVec2 start = ImGui::GetCursorScreenPos();
  const float width = ImGui::GetContentRegionAvail().x;
  constexpr float height = 88.f;
  if (width <= 0.f)
    return;
  const ImVec2 end{start.x + width, start.y + height};
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(start, end, IM_COL32(16, 24, 36, 255), 5.f);
  const ImVec2 center{start.x + width * 0.5f, start.y + height * 0.54f};
  const float radius = height * 0.42f;
  constexpr float range = 5.f;
  draw->AddCircle(center, radius, IM_COL32(94, 111, 132, 255));
  draw->AddCircle(center, radius * .5f, IM_COL32(54, 75, 95, 255));
  draw->AddLine({center.x, center.y - radius}, {center.x, center.y + radius}, IM_COL32(54, 75, 95, 255));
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
                           center.y - distance * float(std::cos(angle))}, 1.6f, IM_COL32(88, 226, 204, 255));
  }
  draw->AddTriangleFilled({center.x, center.y - 5}, {center.x - 4, center.y + 3},
                          {center.x + 4, center.y + 3}, IM_COL32(183, 209, 231, 255));
  draw->AddText({start.x + 9.f, start.y + 7.f}, IM_COL32(157, 178, 200, 255), "5 m radius");
  ImGui::Dummy({width, height});
  if (hits)
    ImGui::Text("%zu of %zu returns  |  Nearest %.2f m", hits, frame.lidarRangesMeters.size(), nearest);
  else
    ImGui::TextDisabled("%zu beams  |  No returns", frame.lidarRangesMeters.size());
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
  float depthRange{5.f};
  float uploadedDepthRange{};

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
  if (!requested || now < state.uploadAgain ||
      (state.descriptors[0] && state.shown == requested && state.uploadedDepthRange == state.depthRange))
    return;
  state.uploadAgain = now + pollInterval;
  std::array<VkDescriptorSet, 2> replacement{};
  std::array<material::TextureResource, 2> textures{};
  try {
    const auto depth = robotics::liveRobotDepthRgba(*requested, state.depthRange);
    auto batch = svc_.allocationManager.beginTextureAllocationBatch();
    const std::array<std::span<const uint8_t>, 2> images{requested->rgbRgba, depth};
    for (size_t index = 0; index < images.size(); ++index) {
      textures[index] = svc_.allocationManager.createTextureFromRgbaPixels(
          index == 0 ? "Robot RGB" : "Robot depth", std::as_bytes(images[index]), requested->width,
          requested->height, VK_FORMAT_R8G8B8A8_SRGB);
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
    state.uploadedDepthRange = state.depthRange;
    state.uploadError.clear();
  } catch (const std::exception& issue) {
    for (const auto descriptor : replacement)
      if (descriptor) ImGui_ImplVulkan_RemoveTexture(descriptor);
    state.uploadError = issue.what();
  }
}

float RendererFrontend::liveRobotSidebarWidth() const {
  if (svc_.config.liveRobotSensorPath.empty())
    return 0.f;
  const auto width = ImGui::GetMainViewport()->WorkSize.x;
  return std::min(std::clamp(width * 0.31f, 305.f, 425.f), width * .49f) + 12.f;
}

void RendererFrontend::drawLiveRobotSensors(float sidebarWidth) {
  if (!liveRobotSensors_ || sidebarWidth <= 12.f)
    return;
  auto& state = *liveRobotSensors_;
  const auto& viewport = *ImGui::GetMainViewport();
  ImGui::SetNextWindowPos({viewport.WorkPos.x + viewport.WorkSize.x - 8.f, viewport.WorkPos.y + 8.f},
                          ImGuiCond_Always, {1.f, 0.f});
  ImGui::SetNextWindowSize({sidebarWidth - 12.f, std::max(1.f, viewport.WorkSize.y - 16.f)}, ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {14.f, 12.f});
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {8.f, 8.f});
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {8.f, 5.f});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 7.f);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, {0.055f, 0.075f, 0.11f, 0.99f});
  ImGui::PushStyleColor(ImGuiCol_TitleBg, {0.10f, 0.15f, 0.22f, 1.f});
  ImGui::PushStyleColor(ImGuiCol_TitleBgActive, {0.10f, 0.15f, 0.22f, 1.f});
  ImGui::PushStyleColor(ImGuiCol_Border, {0.23f, 0.31f, 0.39f, 1.f});
  ImGui::PushStyleColor(ImGuiCol_Button, {0.13f, 0.25f, 0.37f, 1.f});
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, {0.17f, 0.34f, 0.50f, 1.f});
  ImGui::PushFont(nullptr, 15.f);
  if (ImGui::Begin("Robot Sensors", nullptr, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                             ImGuiWindowFlags_NoSavedSettings)) {
    const auto now = Clock::now();
    const auto* frame = state.shown.get();
    if (!frame) {
      ImGui::TextColored(skyColor, "Waiting for sensor data");
      ImGui::TextWrapped("Start the sensor publisher to see the camera and robot telemetry.");
    } else {
      const bool stale = state.stale(now);
      ImGui::TextColored(stale ? warningColor : liveColor, "%s", stale ? "Feed stopped" : "Live feed");
      ImGui::SameLine();
      ImGui::TextDisabled("|  %s", frame->robotId.c_str());
      ImGui::Text("Tick %llu   %.2f s", static_cast<unsigned long long>(frame->tick),
                  double(frame->tick) / frame->ticksPerSecond);
      if (ImGui::Button(state.paused ? "Resume live" : "Pause view"))
        state.paused = !state.paused;
      ImGui::SameLine();
      ImGui::Checkbox("Scene overlay", &state.overlay);
      if (state.paused)
        ImGui::TextDisabled("Showing the paused sample");
      if (!matchesModel(subs_.bimManager.get(), *frame))
        ImGui::TextColored(warningColor, "Sensor source differs from this BIM model");

      ImGui::SeparatorText("Camera");
      constexpr std::array modes{"Both", "RGB", "Depth"};
      for (int index = 0; index < int(modes.size()); ++index) {
        if (index != 0) ImGui::SameLine();
        if (ImGui::RadioButton(modes[size_t(index)], state.cameraMode == index))
          state.cameraMode = index;
      }
      const bool imagesReady = state.descriptors[0] &&
                               svc_.allocationManager.textureImageMatches(state.textures[0]);
      if (imagesReady && state.cameraMode == 0) {
        if (ImGui::BeginTable("Paired camera images", 2, ImGuiTableFlags_SizingStretchSame)) {
          ImGui::TableNextColumn();
          ImGui::TextUnformatted("RGB");
          drawSensorImage(state.descriptors[0], *frame, false, ImGui::GetContentRegionAvail().x);
          ImGui::TableNextColumn();
          ImGui::TextUnformatted("Depth");
          drawSensorImage(state.descriptors[1], *frame, true, ImGui::GetContentRegionAvail().x);
          ImGui::EndTable();
        }
      } else if (imagesReady) {
        const bool depth = state.cameraMode == 2;
        drawSensorImage(state.descriptors[depth ? 1 : 0], *frame, depth, ImGui::GetContentRegionAvail().x);
      }
      if (state.cameraMode != 1) {
        ImGui::SetNextItemWidth(std::min(148.f, ImGui::GetContentRegionAvail().x * .55f));
        const float far = std::min(30.f, static_cast<float>(frame->farMeters));
        const float near = std::min(far, std::max(0.5f, static_cast<float>(frame->nearMeters)));
        state.depthRange = std::clamp(state.depthRange, near, far);
        ImGui::SliderFloat("Depth limit (m)", &state.depthRange, near, far, "%.1f");
        ImGui::TextDisabled("Yellow near  |  Purple far");
      }

      ImGui::SeparatorText("Motion");
      const auto& position = frame->positionMeters;
      const double degrees = 180.0 / std::numbers::pi;
      if (ImGui::BeginTable("Robot motion", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("Property", ImGuiTableColumnFlags_WidthFixed, 81.f);
        ImGui::TableSetupColumn("Measurement");
        const auto label = [](const char* text) {
          ImGui::TableNextRow();
          ImGui::TableSetColumnIndex(0);
          ImGui::TextDisabled("%s", text);
          ImGui::TableSetColumnIndex(1);
        };
        label("Position");
        ImGui::Text("%.2f, %.2f, %.2f m", position[0], position[1], position[2]);
        label("Heading");
        ImGui::Text("%.1f deg", frame->yawRadians * degrees);
        label("Speed");
        ImGui::Text("%.2f m/s", frame->linearMetersPerSecond);
        label("Turn rate");
        ImGui::Text("%.1f deg/s", frame->angularRadiansPerSecond * degrees);
        ImGui::EndTable();
      }
      if (frame->contact) {
        ImGui::TextColored(warningColor, "Contact");
        ImGui::TextWrapped("%s", frame->contact->c_str());
      }
      ImGui::SeparatorText("LiDAR");
      drawLidar(*frame);
    }
    if (!state.readError.empty())
      ImGui::TextWrapped("Sensor update unavailable: %s", state.readError.c_str());
    if (!state.uploadError.empty())
      ImGui::TextWrapped("Camera display unavailable: %s", state.uploadError.c_str());
  }
  ImGui::End();
  ImGui::PopFont();
  ImGui::PopStyleColor(6);
  ImGui::PopStyleVar(5);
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
                   {"positionMeters", frame.positionMeters}});
  }
  json["liveRobotSensors"] = std::move(status);
}

} // namespace container::renderer
