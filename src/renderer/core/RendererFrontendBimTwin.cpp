#include "Container/renderer/core/RendererFrontend.h"

#include "Container/app/AppConfig.h"
#include "Container/app/BimTwinHistoryReplay.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Logger.h"
#include "Container/utility/NativeFilePath.h"

#include <imgui.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <set>
#include <span>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
#include <Windows.h>
#include <cstring>
#else
#include <cerrno>
#include <sys/stat.h>
#endif

namespace container::renderer {
namespace {

constexpr ImU32 plannedColor = IM_COL32(255, 183, 64, 255);
constexpr ImU32 observedColor = IM_COL32(32, 231, 211, 255);
constexpr ImU32 robotColor = IM_COL32(165, 243, 91, 255);
constexpr ImU32 assetColor = IM_COL32(239, 114, 249, 255);
constexpr ImU32 warningColor = IM_COL32(255, 133, 78, 255);
constexpr ImU32 criticalColor = IM_COL32(255, 76, 103, 255);
constexpr ImU32 infoColor = IM_COL32(126, 226, 243, 255);
constexpr ImU32 frustumColor = IM_COL32(108, 160, 255, 255);
constexpr ImU32 occupancyColor = IM_COL32(179, 151, 255, 255);
constexpr ImU32 occupancyFill = IM_COL32(179, 151, 255, 46);
constexpr ImU32 contactColor = IM_COL32(255, 57, 49, 255);
constexpr ImU32 markerBorder = IM_COL32(19, 25, 33, 255);
constexpr double nanosecondsPerSecond = 1'000'000'000.0;
constexpr size_t maxPathSegments = 4096;
constexpr size_t maxMarkers = 256;
constexpr size_t maxAlarmMarkers = 128;
constexpr size_t maxContactMarkers = 128;
constexpr size_t maxFrusta = 128;
constexpr size_t maxOccupiedRuns = 1024;
constexpr size_t maxRunProjections = maxOccupiedRuns * 8;

struct TrackStyle {
  const char* kind;
  const char* label;
};

bool isBimAsset(const robotics::TwinPayload& payload) {
  return std::holds_alternative<robotics::TwinAssetState>(payload) ||
         std::holds_alternative<robotics::TwinEquipmentMeasurement>(payload);
}

uint64_t latestReceiptTimestamp(const robotics::TwinReplay& replay) {
  auto latest = replay.lastTimestamp();
  for (const auto& event : replay.recording().events)
    if (event.receivedTimestampNanoseconds) latest = std::max(latest, *event.receivedTimestampNanoseconds);
  return latest;
}

std::string recordingSourceError(const robotics::BimSensorLabelMap* labels, const robotics::TwinRecording& recording) {
  if (!labels || !labels->sceneSource || !labels->metersPerRendererUnit)
    return "the active model has no BIM source and metre evidence";
  if (labels->sourceNamespace != recording.sourceNamespace)
    return "the active BIM namespace differs from the recording";
  if (labels->sceneSource->layers != recording.sceneSource.layers)
    return "the ordered BIM source fingerprints differ from the recording";
  const auto actual = labels->sceneSource->metersPerUnscaledRendererUnit;
  const auto expected = recording.sceneSource.metersPerUnscaledRendererUnit;
  // Imported float coordinates can round the scale. The physical units must agree.
  if (std::abs(actual - expected) > 1e-6 * std::max(actual, expected))
    return "the active BIM metre scale differs from the recording";
  return {};
}

TrackStyle trackStyle(const robotics::TwinPayload& payload) {
  if (std::holds_alternative<robotics::TwinRobotPose>(payload)) return {"robot-pose", "Robot pose"};
  if (std::holds_alternative<robotics::TwinSensorStatus>(payload)) return {"sensor-status", "Sensor"};
  if (std::holds_alternative<robotics::TwinAssetState>(payload)) return {"bim-asset-state", "BIM asset"};
  if (std::holds_alternative<robotics::TwinEquipmentMeasurement>(payload)) return {"equipment-measurement", "Equipment"};
  if (std::holds_alternative<robotics::TwinRobotHealth>(payload)) return {"robot-health", "Robot health"};
  if (std::holds_alternative<robotics::TwinTaskStatus>(payload)) return {"task-status", "Task"};
  if (std::holds_alternative<robotics::TwinOperatorAlarm>(payload)) return {"operator-alarm", "Alarm"};
  if (std::holds_alternative<robotics::TwinSensorFrustum>(payload)) return {"sensor-frustum", "Camera frustum"};
  if (std::holds_alternative<robotics::TwinOccupancyGrid>(payload)) return {"occupancy-grid", "Occupancy"};
  return {"planned-path", "Planned path"};
}

bool finite(glm::dvec3 point) {
  return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

std::optional<glm::dvec3> robotRendererPosition(glm::dvec3 meters, double metersPerRendererUnit,
                                                glm::dvec3 rootTranslation) {
  // Inverse of the building-local REP-103 transform in coordinate-conventions.md.
  const auto position = glm::dvec3(-meters.y, meters.z, -meters.x) / metersPerRendererUnit + rootTranslation;
  return finite(position) ? std::optional{position} : std::nullopt;
}

ImVec2 screenPoint(const ImGuiViewport& viewport, glm::dvec3 ndc) {
  // Vulkan flips Y in the viewport. ImGui coordinates start at the top left.
  return {viewport.Pos.x + static_cast<float>(0.5 * std::clamp(ndc.x, -32.0, 32.0) + 0.5) * viewport.Size.x,
          viewport.Pos.y + static_cast<float>(0.5 - 0.5 * std::clamp(ndc.y, -32.0, 32.0)) * viewport.Size.y};
}

std::optional<ImVec2> projectPoint(const glm::dmat4& viewProjection, const ImGuiViewport& viewport,
                                   glm::dvec3 position) {
  const glm::dvec4 clip = viewProjection * glm::dvec4(position, 1.0);
  if (!std::isfinite(clip.w) || clip.w <= 0.0)
    return std::nullopt;
  const auto ndc = glm::dvec3(clip) / clip.w;
  if (!finite(ndc) || ndc.z < 0.0 || ndc.z > 1.0)
    return std::nullopt;
  return screenPoint(viewport, ndc);
}

std::array<double, 6> clipDistances(glm::dvec4 p) {
  return {p.w + p.x, p.w - p.x, p.w + p.y, p.w - p.y, p.z, p.w - p.z};
}

std::optional<std::array<ImVec2, 2>> projectSegment(const ImGuiViewport& viewport, glm::dvec4 a, glm::dvec4 b) {
  // Clip to Vulkan's homogeneous frustum before the perspective divide.
  // Reverse-Z still places both depth boundaries at 0 <= z <= w.
  const auto start = clipDistances(a);
  const auto end = clipDistances(b);
  double first = 0.0, last = 1.0;
  for (size_t i = 0; i < start.size(); ++i) {
    if (!std::isfinite(start[i]) || !std::isfinite(end[i]) || (start[i] < 0.0 && end[i] < 0.0))
      return std::nullopt;
    if (start[i] < 0.0)
      first = std::max(first, start[i] / (start[i] - end[i]));
    else if (end[i] < 0.0)
      last = std::min(last, start[i] / (start[i] - end[i]));
  }
  const glm::dvec4 p = glm::mix(a, b, first), q = glm::mix(a, b, last);
  if (first > last || p.w <= 0.0 || q.w <= 0.0)
    return std::nullopt;
  return std::array{screenPoint(viewport, glm::dvec3(p) / p.w), screenPoint(viewport, glm::dvec3(q) / q.w)};
}

ImU32 alarmColor(const robotics::TwinOperatorAlarm& alarm) {
  if (alarm.severity == "critical") return criticalColor;
  if (alarm.severity == "warning") return warningColor;
  return infoColor;
}

void drawTwinOverlayKey() {
  struct LegendEntry {
    ImU32 color;
    const char* label;
  };
  constexpr std::array legend{
      LegendEntry{plannedColor, "Planned path"},
      LegendEntry{observedColor, "Observed path"},
      LegendEntry{robotColor, "Robot pose"},
      LegendEntry{assetColor, "BIM asset"},
      LegendEntry{frustumColor, "Camera frustum"},
      LegendEntry{occupancyColor, "Occupied cells"},
      LegendEntry{contactColor, "Collision contact"},
  };
  const float lineHeight = ImGui::GetTextLineHeight();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  for (const auto& entry : legend) {
    const ImVec2 position = ImGui::GetCursorScreenPos();
    const float centerY = position.y + lineHeight * 0.5f;
    draw->AddLine({position.x, centerY}, {position.x + lineHeight, centerY},
                  entry.color, 3.0f);
    ImGui::Dummy({lineHeight, lineHeight});
    ImGui::SameLine();
    ImGui::TextUnformatted(entry.label);
  }
}

void drawTrackState(const robotics::TwinTrackSample& track, bool assetResolved, bool compact, bool stale) {
  if (const auto* sensor = std::get_if<robotics::TwinSensorStatus>(&track.event.payload)) {
    ImGui::TextUnformatted(sensor->state.c_str());
  } else if (const auto* asset = std::get_if<robotics::TwinAssetState>(&track.event.payload)) {
    ImGui::TextUnformatted(assetResolved ? asset->state.c_str() : "Unresolved BIM asset");
    if (!assetResolved && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", asset->state.c_str());
  } else if (const auto* equipment = std::get_if<robotics::TwinEquipmentMeasurement>(&track.event.payload)) {
    const auto quality = robotics::twinMeasurementQualityName(equipment->quality);
    if (const auto* number = std::get_if<double>(&equipment->value)) ImGui::Text("%.8g %s", *number, equipment->unit.c_str());
    else if (const auto* discrete = std::get_if<std::string>(&equipment->value)) ImGui::TextUnformatted(discrete->c_str());
    else if (compact) ImGui::TextDisabled("—");
    if (compact && stale) {
      ImGui::TextDisabled("Stale");
      ImGui::SetItemTooltip("%.*s%s", static_cast<int>(quality.size()), quality.data(), assetResolved ? "" : " · unresolved");
    } else {
      ImGui::TextDisabled("%.*s%s", static_cast<int>(quality.size()), quality.data(), assetResolved ? "" : " · unresolved");
    }
  } else if (const auto* robot = std::get_if<robotics::TwinRobotPose>(&track.event.payload)) {
    if (robot->contact) {
      if (track.stale)
        ImGui::TextDisabled("Contact");
      else
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(contactColor), "Contact");
      if (ImGui::IsItemHovered()) {
        const auto& point = robot->contact->position;
        ImGui::SetTooltip("%s\nContact %.2f, %.2f, %.2f m\nRobot %.2f, %.2f, %.2f m",
                          robot->contact->otherEntityId.c_str(), point.x, point.y, point.z,
                          robot->position.x, robot->position.y, robot->position.z);
      }
    } else {
      ImGui::Text("%.2f, %.2f, %.2f m", robot->position.x, robot->position.y, robot->position.z);
      if (track.distanceToPlanMeters && ImGui::IsItemHovered())
        ImGui::SetTooltip("%.2f m from plan", *track.distanceToPlanMeters);
    }
  } else if (const auto* plan = std::get_if<robotics::TwinPlannedPath>(&track.event.payload)) {
    ImGui::Text("%zu waypoints", plan->points.size());
  } else if (const auto* health = std::get_if<robotics::TwinRobotHealth>(&track.event.payload)) {
    if (health->batteryPercent)
      ImGui::Text("%s (%.0f%% battery)", health->state.c_str(), *health->batteryPercent);
    else
      ImGui::TextUnformatted(health->state.c_str());
  } else if (const auto* task = std::get_if<robotics::TwinTaskStatus>(&track.event.payload)) {
    if (task->progress)
      ImGui::Text("%s (%.0f%%)", task->state.c_str(), 100.0 * *task->progress);
    else
      ImGui::TextUnformatted(task->state.c_str());
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Task: %s", task->taskId.c_str());
  } else if (const auto* alarm = std::get_if<robotics::TwinOperatorAlarm>(&track.event.payload)) {
    if (alarm->active && !track.stale)
      ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(alarmColor(*alarm)), "%s", alarm->message.c_str());
    else
      ImGui::TextDisabled("%s", alarm->active ? alarm->message.c_str() : "Cleared");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s", alarm->severity.c_str(), alarm->message.c_str());
  } else if (const auto* camera = std::get_if<robotics::TwinSensorFrustum>(&track.event.payload)) {
    ImGui::Text("%u x %u, %.2f m range", camera->width, camera->height, camera->farMeters);
  } else if (const auto* grid = std::get_if<robotics::TwinOccupancyGrid>(&track.event.payload)) {
    ImGui::Text("%u x %u, %.2f m cells", grid->width, grid->height, grid->resolutionMeters);
  }
}

} // namespace

void RendererFrontend::initializeBimTwinReplay() {
  const auto replay = svc_.config.bimTwinReplay;
  if (!replay)
    return;
  mountBimTwinReplay(replay, svc_.config.bimTwinRecordingPath, svc_.config.bimTwinFollowPath,
                     svc_.config.bimTwinStartNanoseconds, svc_.config.bimTwinHistory.get());
}

void RendererFrontend::mountBimTwinReplay(std::shared_ptr<const robotics::TwinReplay> replay,
    std::filesystem::path recordPath, std::filesystem::path followPath, std::optional<uint64_t> start,
    const app::BimTwinHistoryOpen* history) {
  if (!subs_.bimManager)
    throw std::runtime_error("BIM twin replay: no active BIM model");
  if (const auto error = recordingSourceError(bimTwinModelLabels(replay->recording().sourceNamespace), replay->recording()); !error.empty())
    throw std::runtime_error("BIM twin replay: " + error);
  auto& state = bimTwin_.emplace();
  state.replay = replay;
  state.recordingPath = std::move(recordPath);
  state.followPath = std::move(followPath);
  state.followLatest = !state.followPath.empty() && !start;
  state.latestReceiptTimestamp = latestReceiptTimestamp(*replay);
  state.receiptAnchor = std::chrono::steady_clock::now();
  if (history) {
    const auto& range = history->loaded.range;
    state.history.emplace(BimTwinReplayState::IndexedHistory{.info = history->info, .window = range,
        .draftFirst = range.firstTimestampNanoseconds, .draftLast = range.lastTimestampNanoseconds});
  }
  refreshBimTwinBinding();
  seekBimTwinReplay(start.value_or(state.followLatest ? state.lastTimestamp() : state.firstTimestamp()));
}

void RendererFrontend::refreshBimTwinBinding() {
  if (!bimTwin_)
    return;
  auto& state = *bimTwin_;
  const auto* model = subs_.bimManager.get();
  const auto revision = model ? model->metadataRevision() : 0;
  const auto& recording = state.replay->recording();
  const auto* labels = bimTwinModelLabels(recording.sourceNamespace);
  if (state.checkedModel == model && state.checkedRevision == revision && state.checkedLabels == labels)
    return;
  state.checkedModel = model;
  state.checkedRevision = revision;
  state.checkedLabels = labels;
  state.playing = false;
  state.assetObjects.clear();
  state.sourceError.clear();

  state.sourceError = recordingSourceError(labels, recording);
  const auto logger = container::log::ContainerLogger::instance().renderer();
  if (!state.sourceError.empty()) {
    logger->warn("BIM twin replay detached: {}", state.sourceError);
    return;
  }

  for (const auto& event : recording.events)
    if (isBimAsset(event.payload))
      state.assetObjects.try_emplace(event.entityId);
  if (state.assetObjects.empty())
    return;

  std::map<uint32_t, std::vector<uint32_t>*> instances;
  for (const auto& instance : labels->instances) {
    const auto entry = state.assetObjects.find(instance.entityId);
    if (entry != state.assetObjects.end())
      instances.emplace(instance.instanceId, &entry->second);
  }
  for (const auto& element : model->elementMetadata()) {
    if (element.sourceElementIndex >= labels->elements.size())
      continue;
    const auto instance = instances.find(labels->elements[element.sourceElementIndex].instanceId);
    if (instance != instances.end())
      instance->second->push_back(element.objectIndex);
  }
  size_t missing = 0;
  constexpr size_t individualDiagnostics = 8;
  for (const auto& [entity, objects] : state.assetObjects) {
    if (!objects.empty())
      continue;
    if (++missing <= individualDiagnostics)
      logger->warn("BIM twin replay: unresolved BIM asset '{}'", entity);
  }
  if (missing > individualDiagnostics)
    logger->warn("BIM twin replay: {} additional unresolved BIM assets", missing - individualDiagnostics);
}

RendererFrontend::BimTwinReplayState::FileVersion
RendererFrontend::BimTwinReplayState::FileVersion::observe(const std::filesystem::path& path) {
  // An atomic replacement is a different file even when its size and timestamp match.
#ifdef _WIN32
  const auto nativePath = util::nativeFilePath(path);
  const auto handle = CreateFileW(nativePath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE)
    throw std::filesystem::filesystem_error("Could not inspect BIM twin snapshot", path,
                                           {static_cast<int>(GetLastError()), std::system_category()});
  const std::unique_ptr<void, decltype(&CloseHandle)> file(handle, &CloseHandle);
  BY_HANDLE_FILE_INFORMATION information{};
  if (!GetFileInformationByHandle(file.get(), &information))
    throw std::filesystem::filesystem_error("Could not inspect BIM twin snapshot", path,
                                           {static_cast<int>(GetLastError()), std::system_category()});
  const auto combine = [](DWORD high, DWORD low) { return (static_cast<uint64_t>(high) << 32) | low; };
  FileVersion version{
      .modified = {combine(information.ftLastWriteTime.dwHighDateTime, information.ftLastWriteTime.dwLowDateTime), 0},
      .bytes = combine(information.nFileSizeHigh, information.nFileSizeLow),
      .volume = information.dwVolumeSerialNumber,
      .fileId = {combine(information.nFileIndexHigh, information.nFileIndexLow), 0}};
  // Prefer the full identifier on filesystems such as ReFS.
  FILE_ID_INFO identity{};
  if (GetFileInformationByHandleEx(file.get(), FileIdInfo, &identity, sizeof(identity))) {
    version.volume = identity.VolumeSerialNumber;
    static_assert(sizeof(identity.FileId.Identifier) == sizeof(version.fileId));
    std::memcpy(version.fileId.data(), identity.FileId.Identifier, sizeof(identity.FileId.Identifier));
  }
  return version;
#else
  struct stat information{};
  if (::stat(path.c_str(), &information) != 0)
    throw std::filesystem::filesystem_error("Could not inspect BIM twin snapshot", path,
                                           {errno, std::generic_category()});
#ifdef __APPLE__
  const auto modified = information.st_mtimespec;
#else
  const auto modified = information.st_mtim;
#endif
  return {.modified = {static_cast<uint64_t>(modified.tv_sec), static_cast<uint64_t>(modified.tv_nsec)},
          .bytes = static_cast<uintmax_t>(information.st_size),
          .volume = static_cast<uint64_t>(information.st_dev),
          .fileId = {static_cast<uint64_t>(information.st_ino), 0}};
#endif
}

void RendererFrontend::updateBimTwinFollow() {
  auto& state = *bimTwin_;
  if (state.followJob.valid()) {
    if (state.followJob.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
      return;
    if (auto update = state.followJob.get()) {
      state.watchedVersion = update->version;
      if (update->snapshot) {
        const auto& next = update->snapshot->recording();
        const auto& current = state.replay->recording();
        if (next.clockId != current.clockId || next.sourceNamespace != current.sourceNamespace ||
            next.sceneSource.layers != current.sceneSource.layers ||
            next.sceneSource.metersPerUnscaledRendererUnit != current.sceneSource.metersPerUnscaledRendererUnit) {
          update->error = "Snapshot uses a different BIM source, scale or clock";
        } else if (update->snapshot->lastTimestamp() < state.replay->lastTimestamp()) {
          update->error = "Snapshot ends before the latest accepted telemetry";
        } else {
          auto nextReplay = std::move(update->snapshot);
          const auto time = state.followLatest ? nextReplay->lastTimestamp()
              : std::clamp(state.sample.timestampNanoseconds, nextReplay->firstTimestamp(), nextReplay->lastTimestamp());
          state.sample = nextReplay->sample(time);
          state.replay = std::move(nextReplay);
          const auto received = latestReceiptTimestamp(*state.replay);
          if (received > state.latestReceiptTimestamp) {
            state.latestReceiptTimestamp = received;
            state.receiptAnchor = std::chrono::steady_clock::now();
          }
          state.checkedModel = nullptr;
          const bool wasPlaying = state.playing;
          refreshBimTwinBinding();
          state.playing = wasPlaying && state.sourceError.empty();
        }
      }
      if (!update->error.empty() && update->error != state.followError)
        container::log::ContainerLogger::instance().renderer()->warn("BIM twin follow: {}", update->error);
      state.followError = std::move(update->error);
    }
  }

  const auto now = std::chrono::steady_clock::now();
  if (now < state.nextFollowPoll)
    return;
  state.nextFollowPoll = now + std::chrono::milliseconds(500);
  state.followJob = std::async(std::launch::async,
      [path = state.followPath, seen = state.watchedVersion]() -> std::optional<BimTwinReplayState::FollowUpdate> {
        BimTwinReplayState::FollowUpdate update;
        try {
          const auto observed = BimTwinReplayState::FileVersion::observe(path);
          if (seen == observed)
            return std::nullopt;
          try {
            update.snapshot = std::make_shared<const robotics::TwinReplay>(robotics::loadTwinRecording(path));
          } catch (const std::invalid_argument& error) {
            update.error = error.what();
          }
          if (observed != BimTwinReplayState::FileVersion::observe(path))
            return std::nullopt;
          // A stable snapshot can be accepted or rejected once. An I/O error
          // leaves its version unset so a later poll can read the same file.
          update.version = observed;
        } catch (const std::exception& error) {
          update.snapshot.reset();
          update.error = error.what();
        }
        return update;
      });
}

void RendererFrontend::seekBimTwinReplay(uint64_t time) {
  auto& state = *bimTwin_;
  time = std::clamp(time, state.firstTimestamp(), state.lastTimestamp());
  if (state.history) {
    state.history->error.clear();
    if (!state.history->readyAt(time)) {
      state.sample = {.timestampNanoseconds = time};
      return;
    }
  }
  state.sample = state.replay->sample(time);
}

void RendererFrontend::updateBimTwinHistory() {
  auto* state = bimTwin_ && bimTwin_->history && bimTwin_->sourceError.empty() ? &*bimTwin_ : nullptr;
  auto* history = state ? &*state->history : nullptr;
  if (bimTwinHistoryJob_) {
    if (bimTwinHistoryJob_->result.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
      return;
    auto done = std::move(*std::exchange(bimTwinHistoryJob_, std::nullopt));
    // Let a superseded query finish without blocking the editor or replacing the current selection.
    if (history && history->info == done.owner && history->selection.has_value() == done.manual &&
        (!history->selection || history->sameBounds(*history->selection, done.window))) {
      const auto requested = state->sample.timestampNanoseconds;
      if (requested >= done.window.firstTimestampNanoseconds && requested <= done.window.lastTimestampNanoseconds) {
        try {
          auto loaded = done.result.get();
          if (requested >= loaded.range.firstTimestampNanoseconds && requested <= loaded.range.lastTimestampNanoseconds) {
            state->replay = std::move(loaded.replay);
            history->window = std::move(loaded.range);
            history->windowIsManual = done.manual;
            state->checkedModel = nullptr;
            const bool wasPlaying = state->playing;
            refreshBimTwinBinding();
            state->playing = wasPlaying && state->sourceError.empty();
            seekBimTwinReplay(requested);
          }
        } catch (const std::exception& error) {
          history->error = error.what();
          state->playing = false;
        }
      }
    }
  }
  if (!history || history->readyAt(state->sample.timestampNanoseconds) || !history->error.empty())
    return;
  const auto time = state->sample.timestampNanoseconds;
  const bool manual = history->selection.has_value();
  const auto window = history->selection.value_or(app::bimTwinHistoryWindow(*history->info, time));
  try {
    auto result = std::async(std::launch::async,
        [path = state->recordingPath, info = history->info, window, time, manual] {
          return app::loadBimTwinHistoryWindow(path, *info, window, manual ? std::nullopt : std::optional{time});
        });
    bimTwinHistoryJob_.emplace(BimTwinHistoryJob{history->info, window, manual, std::move(result)});
  } catch (const std::exception& error) {
    history->error = error.what();
    state->playing = false;
  }
}

void RendererFrontend::advanceBimTwinReplay(float seconds) {
  refreshBimTwinBinding();
  updateBimTwinHistory();
  if (!bimTwin_)
    return;
  if (!bimTwin_->followPath.empty())
    updateBimTwinFollow();
  if (!bimTwin_->playing || !std::isfinite(seconds) || seconds <= 0.0f)
    return;
  auto& state = *bimTwin_;
  const auto current = state.sample.timestampNanoseconds;
  if (state.history && !state.history->readyAt(current))
    return;
  const auto step = static_cast<uint64_t>(std::min(double(seconds), 0.25) * nanosecondsPerSecond);
  const auto last = state.lastTimestamp();
  const auto next = current + std::min(step, last - current);
  if (next != current)
    seekBimTwinReplay(next);
  if (next == last)
    state.playing = false;
}

uint64_t RendererFrontend::bimTwinEquipmentTime() const {
  const auto& state = *bimTwin_;
  if (!state.followLatest) return state.sample.timestampNanoseconds;
  // Live age uses the elapsed local monotonic time, anchored in the feed's
  // clock at its latest receipt. No wall-clock epoch conversion is implied.
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - state.receiptAnchor).count();
  return state.latestReceiptTimestamp + std::min(static_cast<uint64_t>(std::max<int64_t>(0, elapsed)),
      std::numeric_limits<uint64_t>::max() - state.latestReceiptTimestamp);
}

std::optional<glm::dvec3> RendererFrontend::bimTwinRendererPosition(glm::dvec3 meters) const {
  const auto& model = *subs_.bimManager;
  const auto* labels = bimTwinModelLabels(bimTwin_->replay->recording().sourceNamespace);
  if (!labels || !labels->metersPerRendererUnit) return std::nullopt;
  return robotRendererPosition(meters, *labels->metersPerRendererUnit, glm::dvec3(model.rootTranslation()));
}

std::optional<glm::dvec3> RendererFrontend::bimTwinAssetPosition(std::string_view entity) const {
  const auto found = bimTwin_->assetObjects.find(entity);
  if (found == bimTwin_->assetObjects.end())
    return std::nullopt;
  bool valid = false;
  glm::dvec3 minimum(0.0), maximum(0.0);
  for (const auto object : found->second) {
    const auto metadata = subs_.bimManager->metadataForObject(object);
    if (!metadata || !metadata->bounds.valid)
      continue;
    minimum = valid ? glm::min(minimum, glm::dvec3(metadata->bounds.min)) : glm::dvec3(metadata->bounds.min);
    maximum = valid ? glm::max(maximum, glm::dvec3(metadata->bounds.max)) : glm::dvec3(metadata->bounds.max);
    valid = true;
  }
  if (!valid)
    return std::nullopt;
  return (minimum + maximum) * 0.5;
}

void RendererFrontend::drawLiveRobotPose(glm::dvec3 position, double yaw,
                                        const robotics::TwinSensorFrustum* camera, double metersPerRendererUnit) {
  refreshCameraData();
  const auto& viewport = *ImGui::GetMainViewport();
  const glm::dmat4 viewProjection(buffers_.cameraData.unjitteredViewProj);
  const glm::dvec3 rootTranslation(subs_.bimManager->rootTranslation());
  auto* overlay = ImGui::GetBackgroundDrawList();
  const auto segment = [&](glm::dvec3 a, glm::dvec3 b, ImU32 color, float width) {
    const auto start = robotRendererPosition(a, metersPerRendererUnit, rootTranslation);
    const auto end = robotRendererPosition(b, metersPerRendererUnit, rootTranslation);
    if (start && end) {
      const auto line = projectSegment(viewport, viewProjection * glm::dvec4(*start, 1.0),
                                        viewProjection * glm::dvec4(*end, 1.0));
      if (line) overlay->AddLine((*line)[0], (*line)[1], color, width);
    }
  };
  if (camera) {
    const auto corners = robotics::twinFrustumCorners(*camera);
    for (size_t index = 0; index < 4; ++index) {
      const size_t next = (index + 1) % 4;
      segment(corners[index], corners[next], frustumColor, 2.0f);
      segment(corners[index + 4], corners[next + 4], frustumColor, 2.0f);
      segment(corners[index], corners[index + 4], frustumColor, 2.0f);
    }
  }
  const auto direction = glm::dvec3(std::cos(yaw), std::sin(yaw), 0.0);
  segment(position, position + direction * 0.45, markerBorder, 5.0f);
  segment(position, position + direction * 0.45, robotColor, 2.5f);
  if (const auto world = robotRendererPosition(position, metersPerRendererUnit, rootTranslation)) {
    if (const auto screen = projectPoint(viewProjection, viewport, *world)) {
      overlay->AddCircleFilled(*screen, 7.0f, markerBorder);
      overlay->AddCircleFilled(*screen, 5.0f, robotColor);
      const ImVec2 textPosition{screen->x + 12.f, screen->y + 6.f};
      const auto labelSize = ImGui::CalcTextSize("Robot");
      overlay->AddRectFilled({textPosition.x - 4.f, textPosition.y - 2.f},
                             {textPosition.x + labelSize.x + 4.f, textPosition.y + labelSize.y + 2.f},
                             markerBorder, 3.f);
      overlay->AddText(textPosition, robotColor, "Robot");
    }
  }
}

void RendererFrontend::drawBimTwinHistoryRange() {
  if (!ImGui::CollapsingHeader("History range"))
    return;
  auto& state = *bimTwin_;
  auto& history = *state.history;
  ImU64 start = history.draftFirst;
  ImU64 end = history.draftLast;
  ImGui::TextUnformatted("Start (ns)");
  ImGui::SetNextItemWidth(-1.0f);
  ImGui::InputScalar("##TwinRangeStart", ImGuiDataType_U64, &start);
  ImGui::TextUnformatted("End (ns)");
  ImGui::SetNextItemWidth(-1.0f);
  ImGui::InputScalar("##TwinRangeEnd", ImGuiDataType_U64, &end);
  history.draftFirst = start;
  history.draftLast = end;
  const auto& style = ImGui::GetStyle();
  const float toolbarWidth = ImGui::GetContentRegionAvail().x;
  const float automaticWidth = ImGui::CalcTextSize("Automatic").x + 2.0f * style.FramePadding.x;
  if (ImGui::Button("Apply range")) {
    if (start > end || start < history.info->firstTimestampNanoseconds || end > history.info->lastTimestampNanoseconds) {
      history.rangeError = "Choose an ordered range within the recorded time bounds.";
    } else {
      history.rangeError.clear();
      history.selection = robotics::TwinHistoryRange{.firstTimestampNanoseconds = start, .lastTimestampNanoseconds = end};
      state.playing = false;
      seekBimTwinReplay(state.sample.timestampNanoseconds);
    }
  }
  if (ImGui::GetItemRectSize().x + style.ItemSpacing.x + automaticWidth <= toolbarWidth)
    ImGui::SameLine();
  if (ImGui::Button("Automatic")) {
    history.rangeError.clear();
    history.selection.reset();
    const auto window = app::bimTwinHistoryWindow(*history.info, state.sample.timestampNanoseconds);
    history.draftFirst = window.firstTimestampNanoseconds;
    history.draftLast = window.lastTimestampNanoseconds;
    state.playing = false;
    seekBimTwinReplay(state.sample.timestampNanoseconds);
  }
  ImGui::SetItemTooltip("Restore the full timeline and load windows as you move through it.");
  if (!history.rangeError.empty())
    ImGui::TextWrapped("%s", history.rangeError.c_str());
}

void RendererFrontend::drawBimTwinReplay(const ui::GuiPanelBounds& panel) {
  if (!bimTwin_)
    return;
  auto& state = *bimTwin_;
  const auto& replay = *state.replay;
  const auto& style = ImGui::GetStyle();
  const float scale = style.FontScaleDpi;
  const bool hasPanel = panel.size.x > 0.0f && panel.size.y > 0.0f;
  if (hasPanel && subs_.guiManager->beginWorkspacePanel("BIM Twin Replay", panel)) {
    ImGui::PushFont(nullptr, style.FontSizeBase * 1.18f);
    ImGui::TextUnformatted("BIM Twin Replay");
    ImGui::PopFont();
    if (!state.sourceError.empty()) {
      ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(warningColor), "Replay paused");
      ImGui::TextWrapped("%s", state.sourceError.c_str());
    } else {
      if (state.history)
        drawBimTwinHistoryRange();
      const auto first = state.firstTimestamp();
      const auto last = state.lastTimestamp();
      const bool canFollow = !state.followPath.empty();
      const float toolbarWidth = ImGui::GetContentRegionAvail().x;
      const float transportWidth = ImGui::CalcTextSize("Pause").x +
                                   ImGui::CalcTextSize("Reset").x +
                                   4.0f * style.FramePadding.x + style.ItemSpacing.x;
      const float followWidth = ImGui::GetFrameHeight() + style.ItemInnerSpacing.x +
                                ImGui::CalcTextSize("Follow latest").x;

      ImGui::BeginDisabled(first == last || state.followLatest);
      if (ImGui::Button(state.playing ? "Pause###TwinPlayback" : "Play###TwinPlayback")) {
        if (!state.playing && state.sample.timestampNanoseconds == last)
          seekBimTwinReplay(first);
        state.playing = !state.playing;
      }
      if (transportWidth <= toolbarWidth)
        ImGui::SameLine();
      if (ImGui::Button("Reset")) {
        seekBimTwinReplay(first);
        state.playing = false;
      }
      ImGui::EndDisabled();

      if (canFollow) {
        if (transportWidth + style.ItemSpacing.x + followWidth <= toolbarWidth)
          ImGui::SameLine();
        if (ImGui::Checkbox("Follow latest", &state.followLatest) && state.followLatest) {
          state.playing = false;
          seekBimTwinReplay(last);
        }
        if (!state.followError.empty())
          ImGui::TextWrapped("Keeping the previous snapshot. %s", state.followError.c_str());
      }

      const double zero = 0.0;
      const double duration = double(last - first) / nanosecondsPerSecond;
      double elapsed = double(state.sample.timestampNanoseconds - first) / nanosecondsPerSecond;
      ImGui::TextUnformatted("Timeline");
      ImGui::SameLine();
      ImGui::TextDisabled("%.3f s total", duration);
      ImGui::BeginDisabled(first == last || state.followLatest);
      ImGui::SetNextItemWidth(-1.0f);
      if (ImGui::SliderScalar("##TwinTime", ImGuiDataType_Double, &elapsed, &zero, &duration,
                              "%.3f s", ImGuiSliderFlags_NoInput)) {
        const auto offset = elapsed * nanosecondsPerSecond;
        const auto selected = offset >= double(last - first) ? last : first + static_cast<uint64_t>(offset);
        seekBimTwinReplay(selected);
        state.playing = false;
      }
      ImGui::EndDisabled();
      ImGui::PushTextWrapPos(0.0f);
      ImGui::TextDisabled("Clock  %s", replay.recording().clockId.c_str());
      ImGui::PopTextWrapPos();
      ImGui::SetItemTooltip("%s", replay.recording().clockId.c_str());

      bool awaitingWindow = false;
      if (state.history) {
        ImGui::TextDisabled("Indexed history · %llu events", static_cast<unsigned long long>(state.history->info->eventCount));
        ImU64 timestamp = state.sample.timestampNanoseconds;
        ImGui::TextUnformatted("Time (ns)");
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::InputScalar("##TwinExactTime", ImGuiDataType_U64, &timestamp, nullptr, nullptr, nullptr,
                               ImGuiInputTextFlags_EnterReturnsTrue)) {
          seekBimTwinReplay(timestamp);
          state.playing = false;
        }
        ImGui::SetItemTooltip("Recording time in nanoseconds. Press Enter to seek.");
        awaitingWindow = !state.history->readyAt(state.sample.timestampNanoseconds);
        if (awaitingWindow && state.history->error.empty())
          ImGui::TextDisabled("Loading telemetry window…");
        if (awaitingWindow && !state.history->error.empty()) {
          ImGui::TextWrapped("%s", state.history->error.c_str());
          if (ImGui::SmallButton("Retry window"))
            state.history->error.clear();
        }
      }

      ImGui::Separator();
      ImGui::AlignTextToFramePadding();
      ImGui::Text("Tracks (%zu)", state.sample.tracks.size());
      const float keyWidth = ImGui::CalcTextSize("Overlay key").x + 2.0f * style.FramePadding.x;
      if (toolbarWidth >= ImGui::GetItemRectSize().x + style.ItemSpacing.x + keyWidth)
        ImGui::SameLine();
      if (ImGui::SmallButton("Overlay key"))
        ImGui::OpenPopup("BIM overlay key");
      if (ImGui::BeginPopup("BIM overlay key")) {
        drawTwinOverlayKey();
        ImGui::EndPopup();
      }

      if (state.sample.tracks.empty()) {
        if (!awaitingWindow)
          ImGui::TextDisabled("No observations at this time");
      } else {
        const auto equipmentTime = bimTwinEquipmentTime();
        const ImVec2 tableSize(0.0f, std::max(55.0f * scale, ImGui::GetContentRegionAvail().y));
        constexpr ImGuiTableFlags tableFlags = ImGuiTableFlags_RowBg |
            ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp |
            ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable;
        const float ageWidth = ImGui::CalcTextSize("0.000 s (stale)").x;
        const bool compact = toolbarWidth < ageWidth + 18.0f * ImGui::GetFontSize();
        const float rowHeight = compact ? 2.0f * (ImGui::GetTextLineHeight() + style.CellPadding.y) + style.ItemSpacing.y : 0.0f;
        if (ImGui::BeginTable(compact ? "TwinTracksCompact" : "TwinTracks", compact ? 2 : 3, tableFlags, tableSize)) {
          ImGui::TableSetupColumn("Track", ImGuiTableColumnFlags_WidthStretch, 1.0f);
          ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthStretch, 1.2f);
          if (!compact)
            ImGui::TableSetupColumn("Age", ImGuiTableColumnFlags_WidthFixed, ageWidth);
          ImGui::TableSetupScrollFreeze(0, 1);
          ImGui::TableHeadersRow();
          ImGuiListClipper clipper;
          clipper.Begin(static_cast<int>(state.sample.tracks.size()));
          while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
              const auto& track = state.sample.tracks[static_cast<size_t>(row)];
              const auto* measurement = std::get_if<robotics::TwinEquipmentMeasurement>(&track.event.payload);
              const auto time = measurement ? equipmentTime : state.sample.timestampNanoseconds;
              const auto ageNs = time >= track.event.timestampNanoseconds ? time - track.event.timestampNanoseconds : 0;
              const double age = double(ageNs) / nanosecondsPerSecond;
              const bool stale = ageNs > replay.recording().staleAfterNanoseconds;
              ImGui::TableNextRow(ImGuiTableRowFlags_None, rowHeight);
              ImGui::TableSetColumnIndex(0);
              if (const auto* task = std::get_if<robotics::TwinTaskStatus>(&track.event.payload))
                ImGui::Text("Task / %s", task->taskId.c_str());
              else if (const auto* alarm = std::get_if<robotics::TwinOperatorAlarm>(&track.event.payload))
                ImGui::Text("Alarm / %s", alarm->alarmId.c_str());
              else if (measurement)
                ImGui::TextUnformatted(measurement->name.c_str());
              else
                ImGui::TextUnformatted(trackStyle(track.event.payload).label);
              if (measurement)
                ImGui::SetItemTooltip("%s\n%s\nSource: %s\nAge: %.3f s%s", measurement->name.c_str(),
                                     track.event.entityId.c_str(), track.event.source.c_str(), age, stale ? " (stale)" : "");
              else
                ImGui::SetItemTooltip("%s\nSource: %s\nAge: %.3f s%s", track.event.entityId.c_str(),
                                     track.event.source.c_str(), age, stale ? " (stale)" : "");

              ImGui::TableSetColumnIndex(1);
              drawTrackState(track, !isBimAsset(track.event.payload) ||
                                        bimTwinAssetPosition(track.event.entityId).has_value(), compact, stale);

              if (compact) {
                if (stale && !measurement)
                  ImGui::TextDisabled("Stale");
              } else {
                ImGui::TableSetColumnIndex(2);
                if (stale)
                  ImGui::TextDisabled("%.3f s (stale)", age);
                else
                  ImGui::Text("%.3f s", age);
              }
            }
          }
          ImGui::EndTable();
        }
      }
    }
  }
  if (hasPanel)
    ImGui::End();

  if (!state.sourceError.empty() || !subs_.guiManager->editorOverlaysEnabled())
    return;
  const auto* viewport = ImGui::GetMainViewport();
  refreshCameraData();
  const glm::dmat4 viewProjection(buffers_.cameraData.unjitteredViewProj);
  auto* overlay = ImGui::GetBackgroundDrawList();
  size_t remainingSegments = maxPathSegments / 2;
  size_t remainingMarkers = maxMarkers;
  const auto project = [&](glm::dvec3 meters) -> std::optional<ImVec2> {
    const auto world = bimTwinRendererPosition(meters);
    return world ? projectPoint(viewProjection, *viewport, *world) : std::nullopt;
  };
  const auto drawSegment = [&](glm::dvec3 a, glm::dvec3 b, ImU32 color, float width) {
    const auto start = bimTwinRendererPosition(a), end = bimTwinRendererPosition(b);
    if (start && end) {
      const auto line = projectSegment(*viewport, viewProjection * glm::dvec4(*start, 1.0),
                                       viewProjection * glm::dvec4(*end, 1.0));
      if (line) {
        overlay->AddLine((*line)[0], (*line)[1], color, width);
        return true;
      }
    }
    return false;
  };
  const auto mayBeVisible = [&](std::span<const glm::dvec3> corners) {
    std::array<bool, 6> excluded;
    excluded.fill(true);
    for (const auto& corner : corners) {
      const auto world = bimTwinRendererPosition(corner);
      if (!world)
        return false;
      const auto distances = clipDistances(viewProjection * glm::dvec4(*world, 1.0));
      for (size_t plane = 0; plane < excluded.size(); ++plane)
        excluded[plane] = excluded[plane] && distances[plane] < 0.0;
    }
    return std::ranges::none_of(excluded, [](bool outside) { return outside; });
  };
  size_t remainingRuns = maxOccupiedRuns, remainingProjections = maxRunProjections, remainingFrusta = maxFrusta;
  for (const auto& track : state.sample.tracks) {
    if (track.stale)
      continue;
    if (const auto* grid = std::get_if<robotics::TwinOccupancyGrid>(&track.event.payload)) {
      if (remainingRuns == 0 || remainingProjections == 0)
        continue;
      const glm::dvec3 column = grid->resolutionMeters * glm::dvec3(std::cos(grid->yaw), std::sin(grid->yaw), 0.0);
      const glm::dvec3 row{-column.y, column.x, 0.0};
      const auto u = double(grid->width) * column, v = double(grid->height) * row;
      const std::array bounds{grid->origin, grid->origin + u, grid->origin + u + v, grid->origin + v};
      if (!mayBeVisible(bounds))
        continue;
      for (uint32_t y = 0; y < grid->height && remainingRuns > 0 && remainingProjections > 0; ++y) {
        const auto cells = std::string_view(grid->cells).substr(size_t(y) * grid->width, grid->width);
        for (size_t x = cells.find('#'); x != cells.npos && remainingRuns > 0 && remainingProjections > 0;) {
          auto end = cells.find_first_not_of('#', x);
          if (end == cells.npos) end = cells.size();
          const auto a = grid->origin + double(x) * column + double(y) * row;
          const auto b = a + double(end - x) * column;
          const std::array corners{a, b, b + row, a + row};
          if (mayBeVisible(corners)) {
            const auto p = project(corners[0]), q = project(corners[1]);
            const auto r = project(corners[2]), s = project(corners[3]);
            if (p && q && r && s)
              overlay->AddQuadFilled(*p, *q, *r, *s, occupancyFill);
            for (size_t i = 0; i < corners.size(); ++i)
              drawSegment(corners[i], corners[(i + 1) % corners.size()], occupancyColor, 2.5f);
            --remainingRuns;
          }
          --remainingProjections;
          x = cells.find('#', end);
        }
      }
    } else if (const auto* camera = std::get_if<robotics::TwinSensorFrustum>(&track.event.payload);
               camera && remainingFrusta > 0) {
      const auto corners = robotics::twinFrustumCorners(*camera);
      if (!mayBeVisible(corners))
        continue;
      bool visible = false;
      for (size_t i = 0; i < 4; ++i) {
        const size_t next = (i + 1) % 4;
        visible = drawSegment(corners[i], corners[next], frustumColor, 2.75f) || visible;
        visible = drawSegment(corners[i + 4], corners[next + 4], frustumColor, 2.75f) || visible;
        visible = drawSegment(corners[i], corners[i + 4], frustumColor, 2.75f) || visible;
      }
      if (visible)
        --remainingFrusta;
    }
  }
  const auto drawPath = [&](std::span<const glm::dvec3> path, ImU32 color, float width) {
    if (path.size() < 2 || remainingSegments == 0)
      return;
    // Bound ImGui geometry for long trails while keeping both endpoints.
    const size_t last = path.size() - 1;
    const size_t steps = std::min({last, size_t{256}, remainingSegments});
    const size_t stride = (last + steps - 1) / steps;
    auto previous = project(path.front());
    for (size_t index = stride;; index += stride) {
      --remainingSegments;
      const auto current = project(path[std::min(index, last)]);
      if (previous && current)
        overlay->AddLine(*previous, *current, color, width);
      if (index >= last)
        break;
      previous = current;
    }
  };
  for (const auto& track : state.sample.tracks)
    if (const auto* plan = std::get_if<robotics::TwinPlannedPath>(&track.event.payload))
      drawPath(plan->points, plannedColor, 3.5f);

  remainingSegments += maxPathSegments / 2;
  std::set<std::string_view, std::less<>> drawnAssets;
  for (const auto& track : state.sample.tracks) {
    if (const auto* robot = std::get_if<robotics::TwinRobotPose>(&track.event.payload)) {
      drawPath(track.observedPath, observedColor, 2.5f);
      if (remainingMarkers == 0)
        continue;
      --remainingMarkers;
      if (const auto center = project(robot->position)) {
        const auto ahead = robot->position + 0.40 * glm::dvec3(std::cos(robot->yaw), std::sin(robot->yaw), 0.0);
        if (const auto tip = project(ahead)) {
          overlay->AddLine(*center, *tip, markerBorder, 5.0f);
          overlay->AddLine(*center, *tip, robotColor, 3.0f);
        }
        overlay->AddCircleFilled(*center, 7.0f, markerBorder);
        overlay->AddCircleFilled(*center, 5.0f, robotColor);
      }
    } else if (isBimAsset(track.event.payload)) {
      if (remainingMarkers == 0 || !drawnAssets.insert(track.event.entityId).second)
        continue;
      --remainingMarkers;
      const auto position = bimTwinAssetPosition(track.event.entityId);
      if (!position)
        continue;
      if (const auto center = projectPoint(viewProjection, *viewport, *position)) {
        const ImVec2 diamond[]{{center->x, center->y - 8}, {center->x + 8, center->y},
                               {center->x, center->y + 8}, {center->x - 8, center->y}};
        overlay->AddQuadFilled(diamond[0], diamond[1], diamond[2], diamond[3], assetColor);
        overlay->AddQuad(diamond[0], diamond[1], diamond[2], diamond[3], markerBorder, 2.0f);
      }
    }
  }
  size_t remainingAlarms = maxAlarmMarkers;
  for (const auto& track : state.sample.tracks) {
    if (remainingAlarms == 0)
      break;
    const auto* alarm = std::get_if<robotics::TwinOperatorAlarm>(&track.event.payload);
    if (!alarm || !alarm->active || track.stale)
      continue;
    if (const auto center = project(alarm->position)) {
      const ImVec2 top{center->x, center->y - 13.0f};
      const ImVec2 left{center->x - 12.0f, center->y + 9.0f};
      const ImVec2 right{center->x + 12.0f, center->y + 9.0f};
      overlay->AddTriangleFilled(top, right, left, alarmColor(*alarm));
      overlay->AddTriangle(top, right, left, markerBorder, 2.0f);
      overlay->AddLine({center->x, center->y - 5.0f}, {center->x, center->y + 1.0f}, markerBorder, 2.0f);
      overlay->AddCircleFilled({center->x, center->y + 5.0f}, 1.25f, markerBorder, 8);
      --remainingAlarms;
    }
  }
  size_t remainingContacts = maxContactMarkers;
  for (const auto& track : state.sample.tracks) {
    if (remainingContacts == 0)
      break;
    const auto* robot = std::get_if<robotics::TwinRobotPose>(&track.event.payload);
    if (!robot || !robot->contact || track.stale)
      continue;
    if (const auto center = project(robot->contact->position)) {
      overlay->AddCircle(*center, 10.0f, markerBorder, 20, 6.0f);
      overlay->AddCircle(*center, 10.0f, contactColor, 20, 3.0f);
      overlay->AddCircleFilled(*center, 3.0f, markerBorder, 12);
      overlay->AddCircleFilled(*center, 2.0f, contactColor, 12);
      --remainingContacts;
    }
  }
}

nlohmann::json RendererFrontend::bimTwinCaptureTelemetry() const {
  using Json = nlohmann::json;
  const auto xyz = [](const std::optional<glm::dvec3>& point) {
    return point ? Json::array({point->x, point->y, point->z}) : Json(nullptr);
  };
  const auto& state = *bimTwin_;
  const auto& recording = state.replay->recording();
  const bool matched = state.sourceError.empty();
  Json tracks = Json::array();
  std::set<std::string_view, std::less<>> resolved, unresolved;
  if (matched) {
    for (const auto& track : state.sample.tracks) {
      Json row{{"kind", trackStyle(track.event.payload).kind}, {"entityId", track.event.entityId},
               {"eventTimestampNanoseconds", track.event.timestampNanoseconds},
               {"source", track.event.source}, {"stale", track.stale}};
      if (const auto* robot = std::get_if<robotics::TwinRobotPose>(&track.event.payload)) {
        row["positionMeters"] = xyz(robot->position);
        row["rendererPosition"] = xyz(bimTwinRendererPosition(robot->position));
        row["yaw"] = robot->yaw;
        row["observedPointCount"] = track.observedPath.size();
        row["distanceToPlanMeters"] = track.distanceToPlanMeters ? Json(*track.distanceToPlanMeters) : Json(nullptr);
        if (robot->contact) {
          const auto& contact = *robot->contact;
          row["contact"] = {{"otherEntityId", contact.otherEntityId},
                            {"positionMeters", xyz(contact.position)},
                            {"rendererPosition", xyz(bimTwinRendererPosition(contact.position))}};
          if (contact.normal)
            row["contact"]["normal"] = xyz(contact.normal);
        }
      } else if (const auto* asset = std::get_if<robotics::TwinAssetState>(&track.event.payload)) {
        const auto position = bimTwinAssetPosition(track.event.entityId);
        row["state"] = asset->state;
        row["rendererPosition"] = xyz(position);
        (position ? resolved : unresolved).insert(track.event.entityId);
      } else if (const auto* measurement = std::get_if<robotics::TwinEquipmentMeasurement>(&track.event.payload)) {
        const auto position = bimTwinAssetPosition(track.event.entityId);
        row["rendererPosition"] = xyz(position);
        row["receivedTimestampNanoseconds"] = *track.event.receivedTimestampNanoseconds;
        row["channel"] = measurement->channel;
        row["name"] = measurement->name;
        row["type"] = robotics::twinMeasurementTypeName(measurement->type);
        row["unit"] = measurement->unit;
        row["quality"] = robotics::twinMeasurementQualityName(measurement->quality);
        if (const auto* number = std::get_if<double>(&measurement->value)) row["value"] = *number;
        else if (const auto* discrete = std::get_if<std::string>(&measurement->value)) row["value"] = *discrete;
        else row["value"] = nullptr;
        (position ? resolved : unresolved).insert(track.event.entityId);
      } else if (const auto* sensor = std::get_if<robotics::TwinSensorStatus>(&track.event.payload)) {
        row["state"] = sensor->state;
      } else if (const auto* plan = std::get_if<robotics::TwinPlannedPath>(&track.event.payload)) {
        row["pointCount"] = plan->points.size();
      } else if (const auto* health = std::get_if<robotics::TwinRobotHealth>(&track.event.payload)) {
        row["state"] = health->state;
        row["batteryPercent"] = health->batteryPercent ? Json(*health->batteryPercent) : Json(nullptr);
      } else if (const auto* task = std::get_if<robotics::TwinTaskStatus>(&track.event.payload)) {
        row["taskId"] = task->taskId;
        row["state"] = task->state;
        row["progress"] = task->progress ? Json(*task->progress) : Json(nullptr);
      } else if (const auto* alarm = std::get_if<robotics::TwinOperatorAlarm>(&track.event.payload)) {
        row["alarmId"] = alarm->alarmId;
        row["severity"] = alarm->severity;
        row["message"] = alarm->message;
        row["active"] = alarm->active;
        row["position"] = xyz(alarm->position);
        row["rendererPosition"] = xyz(bimTwinRendererPosition(alarm->position));
      } else if (const auto* camera = std::get_if<robotics::TwinSensorFrustum>(&track.event.payload)) {
        Json corners = Json::array();
        for (const auto& point : robotics::twinFrustumCorners(*camera))
          corners.push_back(xyz(bimTwinRendererPosition(point)));
        row["rendererCorners"] = std::move(corners);
      } else if (const auto* grid = std::get_if<robotics::TwinOccupancyGrid>(&track.event.payload)) {
        row["width"] = grid->width;
        row["height"] = grid->height;
        row["yaw"] = grid->yaw;
        row["resolutionMeters"] = grid->resolutionMeters;
        row["origin"] = xyz(grid->origin);
        row["rendererOrigin"] = xyz(bimTwinRendererPosition(grid->origin));
        row["occupiedCells"] = std::ranges::count(grid->cells, '#');
      }
      tracks.push_back(std::move(row));
    }
  }
  Json result{{"sourceMatched", matched}, {"sourceError", state.sourceError},
              {"sourceNamespace", recording.sourceNamespace}, {"clockId", recording.clockId},
              {"timestampNanoseconds", state.sample.timestampNanoseconds}, {"playing", state.playing},
              {"resolvedAssetCount", resolved.size()}, {"unresolvedAssetCount", unresolved.size()}, {"tracks", std::move(tracks)}};
  if (!state.followPath.empty()) {
    result["following"] = state.followLatest;
    result["followError"] = state.followError;
  }
  if (state.history) {
    const auto& history = *state.history;
    result["indexedHistory"] = {{"eventCount", history.info->eventCount},
        {"firstTimestampNanoseconds", history.info->firstTimestampNanoseconds},
        {"lastTimestampNanoseconds", history.info->lastTimestampNanoseconds},
        {"rangeFirstTimestampNanoseconds", state.firstTimestamp()},
        {"rangeLastTimestampNanoseconds", state.lastTimestamp()},
        {"automaticRange", !history.selection},
        {"windowFirstTimestampNanoseconds", history.window.firstTimestampNanoseconds},
        {"windowLastTimestampNanoseconds", history.window.lastTimestampNanoseconds},
        {"windowEventCount", recording.events.size()},
        {"loading", matched && !history.readyAt(state.sample.timestampNanoseconds) && history.error.empty()},
        {"error", history.error}};
  }
  return result;
}

} // namespace container::renderer
