#include "Container/renderer/core/RendererFrontend.h"

#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/scene/CameraController.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewProject.h"

#include <algorithm>
#include <fstream>
#include <stdexcept>

namespace container::renderer {
namespace {

std::pair<int32_t, int32_t> PlaybackBounds(const util::BimConstructionSchedule& schedule) {
  static const int32_t firstSupported = util::ParseBimScheduleDate("0001-01-01");
  static const int32_t lastSupported = util::ParseBimScheduleDate("9999-12-31");
  const auto [first, last] = util::BimScheduleDateRange(schedule.tasks);
  return {std::max(firstSupported, first - 1), std::min(lastSupported, last + 1)};
}

std::vector<util::BimScheduleTask> ReadConstructionSchedule(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) throw std::runtime_error("Could not open the schedule CSV.");
  const auto bytes = file.tellg();
  if (bytes <= 0 || bytes > std::streamoff(util::kMaxBimScheduleCsvBytes))
    throw std::runtime_error("Choose a non-empty schedule CSV of at most 8 MiB.");
  std::string text(static_cast<size_t>(bytes), '\0');
  file.seekg(0);
  if (!file.read(text.data(), static_cast<std::streamsize>(text.size())) ||
      file.peek() != std::char_traits<char>::eof())
    throw std::runtime_error("The schedule CSV changed or became unreadable while loading.");
  return util::ParseBimConstructionScheduleCsv(text);
}

const char* TaskActionLabel(util::BimTaskAction action) {
  switch (action) {
    case util::BimTaskAction::Install: return "Install";
    case util::BimTaskAction::Remove: return "Remove";
    case util::BimTaskAction::Temporary: return "Temporary";
  }
  return "Unknown";
}

std::string TaskDates(const util::BimScheduleTask& task) {
  const auto display = [](const std::optional<int32_t>& day) {
    return day ? util::FormatBimScheduleDate(*day) : std::string("Unknown");
  };
  return "Planned  " + util::FormatBimScheduleDate(task.plannedStart) + " to " +
         util::FormatBimScheduleDate(task.plannedFinish) + "\nActual  " +
         display(task.actualStart) + " to " + display(task.actualFinish);
}

} // namespace

void RendererFrontend::restoreConstructionSchedule(const std::optional<util::BimConstructionSchedule>& document) {
  constructionSchedule_.document = document;
  constructionSchedule_.csvName.clear();
  constructionSchedule_.error.clear();
  refreshConstructionSchedule(true, true);
}

void RendererFrontend::processConstructionScheduleUi() {
  auto& playback = constructionSchedule_;
  auto& gui = *subs_.guiManager;
  const auto request = gui.consumeBimConstructionScheduleUiRequests();
  const bool changed = request.clear || request.importPath || request.enabled || request.track || request.activeDate;
  bool resolve = request.clear;
  if (request.clear) {
    playback.document.reset();
    playback.csvName.clear();
    playback.error.clear();
  }
  if (request.importPath) {
    try {
      const auto source = currentConstructionScheduleSource();
      if (!source || modelLoadPending())
        throw std::runtime_error("Open a verified IFC model before importing a schedule.");
      const auto path = util::pathFromUtf8(*request.importPath);
      util::BimConstructionSchedule document{.sourceKey = source->sourceKey,
                                              .sourceRevision = source->fingerprint,
                                              .tasks = ReadConstructionSchedule(path)};
      document.date = PlaybackBounds(document).first;
      playback.csvName = util::pathToUtf8(path.filename());
      playback.document = std::move(document);
      playback.error.clear();
      resolve = true;
    } catch (const std::exception& error) {
      playback.error = error.what();
    }
  }
  if (auto& document = playback.document) {
    if (request.enabled) document->enabled = *request.enabled;
    if (request.track) document->track = *request.track;
    if (request.activeDate) {
      const auto [first, last] = PlaybackBounds(*document);
      document->date = std::clamp(*request.activeDate, std::min(first, document->date), std::max(last, document->date));
    }
  }
  refreshConstructionSchedule(changed, resolve);
  if (request.selectObjectIndex && playback.sourceAvailable && !modelLoadPending() &&
      std::ranges::any_of(playback.taskTargets, [&](const auto& task) {
        return std::ranges::contains(task.objects, *request.selectObjectIndex);
      }))
    focusBimObject(*request.selectObjectIndex);
}

void RendererFrontend::resolveConstructionScheduleTasks() {
  auto& playback = constructionSchedule_;
  playback.taskTargets.clear();
  playback.tasksByObject.clear();
  if (!playback.sourceAvailable) return;

  auto& bim = *subs_.bimManager;
  const auto& tasks = playback.document->tasks;
  for (size_t taskIndex = 0; taskIndex < tasks.size(); ++taskIndex) {
    auto& taskTargets = playback.taskTargets.emplace_back();
    for (const auto& binding : tasks[taskIndex].bindings) {
      std::vector<uint32_t> objects;
      std::string_view sourceId;
      std::optional<uint32_t> occurrence;
      bool ambiguous = false;
      for (const auto index : bim.objectIndicesForGuid(binding.ifcGuid)) {
        const auto metadata = bim.metadataForObject(index);
        if (!metadata || (!binding.ifcSourceId.empty() && metadata->sourceId != binding.ifcSourceId)) continue;
        if (objects.empty()) sourceId = metadata->sourceId;
        else if (sourceId != metadata->sourceId) ambiguous = true;
        const auto surface = bim.measurementSurfaceOccurrenceForObject(index);
        if (surface != std::numeric_limits<uint32_t>::max()) {
          if (occurrence && *occurrence != surface) ambiguous = true;
          occurrence = surface;
        }
        objects.push_back(index);
      }
      if (objects.empty()) {
        ++taskTargets.missing;
      } else if (ambiguous) {
        ++taskTargets.ambiguous;
      } else {
        ++taskTargets.resolved;
        const auto target = occurrence.value_or(objects.front());
        if (!std::ranges::contains(taskTargets.objects, target)) taskTargets.objects.push_back(target);
        for (uint32_t index : objects) {
          auto& indices = playback.tasksByObject[index];
          if (indices.empty() || indices.back() != taskIndex) indices.push_back(taskIndex);
        }
      }
    }
  }
}

void RendererFrontend::refreshConstructionSchedule(bool changed, bool resolve) {
  auto& playback = constructionSchedule_;
  const auto source = playback.document ? currentConstructionScheduleSource() : std::nullopt;
  const bool available = source && playback.document->sourceKey == source->sourceKey &&
      playback.document->sourceRevision == source->fingerprint;
  const auto revision = available ? subs_.bimManager->metadataRevision() : 0u;
  const bool bindingChanged = resolve || playback.sourceAvailable != available || playback.metadataRevision != revision;
  if (bindingChanged) {
    playback.sourceAvailable = available;
    playback.metadataRevision = revision;
    resolveConstructionScheduleTasks();
    changed = true;
  }
  if (!changed) return;

  std::shared_ptr<const std::vector<uint8_t>> nextMask;
  if (available && playback.document->enabled && !playback.tasksByObject.empty()) {
    const auto& document = *playback.document;
    auto mask = std::make_shared<std::vector<uint8_t>>(subs_.bimManager->objectData().size(), 1u);
    std::vector<const util::BimScheduleTask*> tasks;
    bool filtered = false;
    for (const auto& [object, indices] : playback.tasksByObject) {
      if (object >= mask->size()) continue;
      tasks.clear();
      for (const auto taskIndex : indices) tasks.push_back(&document.tasks[taskIndex]);
      if (util::EvaluateBimSchedulePresence(tasks, document.date, document.track) == util::BimSchedulePresence::Absent) {
        (*mask)[object] = 0u;
        filtered = true;
      }
    }
    if (filtered) nextMask = std::move(mask);
  }
  if (playback.mask != nextMask && (!playback.mask || !nextMask || *playback.mask != *nextMask)) {
    playback.mask = std::move(nextMask);
    ++playback.visibilityGeneration;
    composeConstructionScheduleVisibility();
  } else if (bindingChanged) {
    composeConstructionScheduleVisibility();
  }
  publishConstructionScheduleUi();
}

void RendererFrontend::composeConstructionScheduleVisibility() {
  auto& playback = constructionSchedule_;
  playback.combinedMask = playback.mask;
  if (!playback.mask || !bimViewpointVisibilityMask_ || playback.metadataRevision != bimViewpointVisibilityRevision_)
    return;
  auto combined = std::make_shared<std::vector<uint8_t>>(*playback.mask);
  for (size_t index = 0; index < std::min(combined->size(), bimViewpointVisibilityMask_->size()); ++index)
    (*combined)[index] &= (*bimViewpointVisibilityMask_)[index];
  playback.combinedMask = std::move(combined);
}

void RendererFrontend::publishConstructionScheduleUi() {
  if (!subs_.guiManager) return;
  const auto& playback = constructionSchedule_;
  ui::BimConstructionScheduleUiState state;
  if (playback.document) {
    const auto& document = *playback.document;
    state.sourcePath = playback.csvName.empty() ? "Saved project schedule" : playback.csvName;
    const auto [first, last] = PlaybackBounds(document);
    state.firstDate = std::min(first, document.date);
    state.lastDate = std::max(last, document.date);
    state.activeDate = document.date;
    state.track = document.track;
    state.canEnable = playback.sourceAvailable && !playback.tasksByObject.empty();
    state.enabled = document.enabled && state.canEnable;
    if (!playback.sourceAvailable)
      state.diagnostic = "Open the schedule's original BIM source revision to enable playback.";
    else if (!state.canEnable)
      state.diagnostic = "No tasks match IFC occurrences in the active source.";
    state.rows.reserve(document.tasks.size());
    for (size_t index = 0; index < document.tasks.size(); ++index) {
      const auto& task = document.tasks[index];
      auto& row = state.rows.emplace_back();
      row.taskId = task.id;
      row.action = TaskActionLabel(task.action);
      row.dates = TaskDates(task);
      row.plannedState = util::EvaluateBimScheduleTaskState(task, document.date, util::BimScheduleTrack::Planned);
      row.actualState = util::EvaluateBimScheduleTaskState(task, document.date, util::BimScheduleTrack::Actual);
      if (playback.sourceAvailable) {
        const auto& targets = playback.taskTargets[index];
        row.mapping = std::to_string(targets.resolved) + " / " + std::to_string(task.bindings.size()) + " bound";
        if (targets.missing) row.mapping += " · " + std::to_string(targets.missing) + " unmapped";
        if (targets.ambiguous) row.mapping += " · " + std::to_string(targets.ambiguous) + " ambiguous";
        row.targets = targets.objects;
      } else {
        row.mapping = "Source unavailable";
      }
    }
  }
  if (!playback.error.empty()) {
    state.diagnostic = playback.error;
    state.diagnosticIsError = true;
  }
  subs_.guiManager->setBimConstructionScheduleUiState(std::move(state));
}

void RendererFrontend::focusBimObject(uint32_t objectIndex) {
  selectBimObject(objectIndex);
  if (selectedBimObjectIndex_ == objectIndex && subs_.cameraController) {
    syncCameraSelectionPivotOverride();
    subs_.cameraController->frameNodeOrScene(scene::SceneGraph::kInvalidNode);
  }
}

} // namespace container::renderer
