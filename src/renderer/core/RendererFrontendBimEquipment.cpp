#include "Container/renderer/core/RendererFrontend.h"

#include "Container/app/BimTwinHistoryReplay.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/robotics/BimSensorLabels.h"
#include "Container/robotics/TwinEquipment.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/BimEquipmentUi.h"
#include "Container/utility/GuiManager.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <future>
#include <map>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
using robotics::BimSensorLabelMap;
using robotics::TwinEquipmentAsset;
using robotics::TwinEquipmentBinding;
using robotics::TwinEquipmentBindings;
using robotics::TwinEquipmentCatalog;
using robotics::TwinEquipmentResolution;
using robotics::TwinReplay;
using Command = ui::BimEquipmentRequest::Command;

constexpr std::string_view defaultSourceNamespace = "bim-equipment";

template<class T>
bool ready(std::future<T>& future) {
  return future.valid() && future.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

bool isOccurrence(const robotics::BimSensorInstance& instance) {
  // The shared sensor inventory also labels standalone draw representations.
  // They have no semantic occurrence in the ingest catalog.
  return !instance.entityId.contains("/representation/");
}

TwinEquipmentCatalog assetCatalog(const BimSensorLabelMap& labels) {
  std::vector<TwinEquipmentAsset> assets;
  assets.reserve(labels.instances.size());
  for (const auto& entry : labels.instances)
    if (isOccurrence(entry)) assets.push_back({entry.entityId, entry.guid});
  return TwinEquipmentCatalog(assets);
}

struct ModelIdentity {
  const BimManager* model{};
  uint64_t revision{};
  std::string sourceNamespace;
  bool operator==(const ModelIdentity&) const = default;
};

struct RecordingRequest {
  fs::path path;
  std::shared_ptr<const TwinReplay> replay;
  std::optional<app::BimTwinHistoryOpen> history;
  ModelIdentity modelAtOpen;
  bool follow{};
};

struct FileResult {
  fs::path path;
  std::optional<TwinEquipmentBindings> bindings;
  std::optional<RecordingRequest> recording;
};

std::pair<std::optional<TwinEquipmentAsset>, std::string> selectedAsset(
    const BimManager* model, const BimSensorLabelMap* labels, uint32_t object) {
  if (!model || !labels) return {};
  const auto metadata = model->metadataForObject(object);
  if (!metadata || metadata->sourceElementIndex >= labels->elements.size()) return {};
  const auto index = labels->elements[metadata->sourceElementIndex].instanceId;
  if (!index || index > labels->instances.size()) return {};
  const auto& row = labels->instances[index - 1];
  if (row.instanceId != index || !isOccurrence(row)) return {};
  const auto name = metadata->displayName.empty() ? metadata->type : metadata->displayName;
  return {TwinEquipmentAsset{row.entityId, row.guid}, std::string(name)};
}

auto bindingKey(const TwinEquipmentBinding& row) {
  return std::tie(row.source, row.channel);
}

bool isIndexedHistory(const fs::path& path) {
  constexpr std::string_view header{"SQLite format 3\0", 16};
  std::array<char, header.size()> magic{};
  std::ifstream input(path, std::ios::binary);
  return input.read(magic.data(), magic.size()) && std::string_view(magic.data(), magic.size()) == header;
}

} // namespace

struct RendererFrontend::BimEquipmentSession {
  TwinEquipmentBindings document;
  fs::path bindingsPath;
  std::string status, recordingStatus, identityStatus;
  bool dirty{};
  std::future<FileResult> fileJob;
  Command operation{};
  std::optional<RecordingRequest> pendingRecording;

  ModelIdentity checked, building, catalogIdentity;
  std::shared_ptr<const BimSensorLabelMap> labels;
  const BimSensorLabelMap* catalogLabels{};
  std::optional<TwinEquipmentCatalog> catalog;
  std::future<BimSensorLabelMap> identityJob;
  std::shared_ptr<const std::vector<ui::BimEquipmentBindingRow>> rows;

  void retainBindings(TwinEquipmentBindings next, bool modified) {
    document = std::move(next);
    dirty = modified;
    rows.reset();
  }

  void requestFile(const ui::BimEquipmentRequest& request, ModelIdentity modelAtOpen) {
    if (fileJob.valid() || pendingRecording) return;
    if (request.command == Command::OpenBindings && dirty && !request.discardChanges)
      throw std::invalid_argument("Save the current equipment bindings or confirm discarding your changes.");
    const auto selected = request.path.empty() && request.command == Command::SaveBindings ? bindingsPath : request.path;
    if (selected.empty()) throw std::invalid_argument("Choose a file path.");
    const auto path = fs::absolute(selected).lexically_normal();
    operation = request.command;
    if (operation == Command::OpenRecording) {
      recordingStatus.clear();
      fileJob = std::async(std::launch::async, [path, modelAtOpen = std::move(modelAtOpen), follow = request.follow] {
        RecordingRequest recording{.path = path, .modelAtOpen = modelAtOpen};
        if (isIndexedHistory(path)) {
          recording.history = app::openBimTwinHistory(path);
          recording.replay = recording.history->loaded.replay;
        } else {
          recording.replay = std::make_shared<const TwinReplay>(robotics::loadTwinRecording(path));
          recording.follow = follow;
        }
        return FileResult{.recording = std::move(recording)};
      });
    } else if (operation == Command::OpenBindings) {
      status.clear();
      fileJob = std::async(std::launch::async, [path] {
        return FileResult{.path = path, .bindings = robotics::loadTwinEquipmentBindings(path)};
      });
    } else {
      if (document.sourceNamespace.empty()) throw std::invalid_argument("Bind equipment to a BIM occurrence before saving.");
      auto saved = document;
      if (catalog) {
        for (auto& row : saved.bindings) {
          const auto resolution = catalog->resolve(row);
          if (resolution.status != TwinEquipmentResolution::Status::Resolved) continue;
          row.entityId = resolution.entityId;
          row.ifcGuid = resolution.ifcGuid;
        }
      }
      // Saving the current document replaces it atomically. Save As reserves
      // a fresh file so a mistyped path cannot overwrite an unrelated mapping.
      const auto publication = path == bindingsPath ? util::AtomicFilePublication::ReplaceExisting :
          util::AtomicFilePublication::CreateNew;
      status.clear();
      fileJob = std::async(std::launch::async, [path, saved = std::move(saved), publication]() mutable {
        util::writeFileAtomically(path, robotics::serializeTwinEquipmentBindings(saved), publication);
        return FileResult{.path = path, .bindings = std::move(saved)};
      });
    }
  }

  void edit(const ui::BimEquipmentRequest& request, const std::optional<TwinEquipmentAsset>& asset,
            std::string_view sourceNamespace) {
    if (fileJob.valid()) return;
    auto next = document;
    const auto original = std::tie(request.originalSource, request.originalChannel);
    const auto found = std::ranges::find_if(next.bindings, [&](const auto& row) { return bindingKey(row) == original; });
    const bool replacing = !request.originalSource.empty() || !request.originalChannel.empty();
    if (replacing && found == next.bindings.end()) throw std::invalid_argument("The original channel binding no longer exists.");
    if (request.command == Command::Remove) {
      if (found != next.bindings.end()) next.bindings.erase(found);
    } else {
      auto row = request.binding;
      if (request.bindSelected) {
        if (!asset || sourceNamespace.empty()) throw std::invalid_argument("Select a BIM occurrence with a verified identity.");
        if (next.sourceNamespace.empty()) next.sourceNamespace = sourceNamespace;
        if (sourceNamespace != next.sourceNamespace) throw std::invalid_argument("The selected model and bindings use different namespaces.");
        row.entityId = asset->entityId;
        row.ifcGuid = asset->ifcGuid;
      } else {
        if (!replacing) throw std::invalid_argument("A new channel needs a selected BIM occurrence.");
        row.entityId = found->entityId;
        row.ifcGuid = found->ifcGuid;
      }
      if (replacing) *found = std::move(row);
      else next.bindings.push_back(std::move(row));
    }
    if (next == document) return;
    robotics::validateTwinEquipmentBindings(next);
    std::ranges::sort(next.bindings, {}, bindingKey);
    retainBindings(std::move(next), true);
    status.clear();
  }
};

const BimSensorLabelMap* RendererFrontend::bimTwinModelLabels(std::string_view sourceNamespace) const {
  const auto* model = subs_.bimManager.get();
  if (!model || !model->hasScene()) return nullptr;
  const auto* native = model->sensorLabels();
  if (native && native->sourceNamespace == sourceNamespace) return native;
  if (bimEquipment_ && bimEquipment_->labels && bimEquipment_->checked.model == model &&
      bimEquipment_->checked.revision == model->metadataRevision() &&
      bimEquipment_->labels->sourceNamespace == sourceNamespace) return bimEquipment_->labels.get();
  return native;
}

void RendererFrontend::processBimEquipment() {
  if (!subs_.guiManager) return;
  auto& gui = *subs_.guiManager;
  auto requests = gui.consumeBimEquipmentRequests();
  if (!bimEquipment_ && !gui.bimEquipmentVisible() && requests.empty()) return;
  if (!bimEquipment_) bimEquipment_ = std::make_shared<BimEquipmentSession>();
  auto& state = *bimEquipment_;
  const auto* model = subs_.bimManager.get();
  const bool hasSource = model && model->hasScene() && !model->modelPath().empty();
  const ModelIdentity modelAtOpen{hasSource ? model : nullptr, hasSource ? model->metadataRevision() : 0};

  if (ready(state.fileJob)) {
    try {
      auto result = state.fileJob.get();
      if (result.bindings) {
        state.retainBindings(std::move(*result.bindings), false);
        state.bindingsPath = std::move(result.path);
        state.status = state.operation == Command::SaveBindings ? "Saved equipment bindings" : "Opened equipment bindings";
      } else if (result.recording) {
        if (result.recording->modelAtOpen != modelAtOpen)
          throw std::invalid_argument("The BIM model changed while opening the recording. Open it again with the matching model.");
        const auto& requestedNamespace = result.recording->replay->recording().sourceNamespace;
        if (!state.document.sourceNamespace.empty() && state.document.sourceNamespace != requestedNamespace)
          throw std::invalid_argument("The recording and the open equipment bindings use different BIM namespaces.");
        state.pendingRecording = std::move(result.recording);
      }
    } catch (const std::exception& error) {
      if (state.operation == Command::OpenRecording) state.recordingStatus = error.what();
      else state.status = error.what();
    }
  }

  const auto* native = hasSource ? model->sensorLabels() : nullptr;
  auto sourceNamespace = state.document.sourceNamespace;
  if (sourceNamespace.empty()) {
    if (state.pendingRecording) sourceNamespace = state.pendingRecording->replay->recording().sourceNamespace;
    else if (bimTwin_) sourceNamespace = bimTwin_->replay->recording().sourceNamespace;
    else if (native) sourceNamespace = native->sourceNamespace;
    else sourceNamespace = defaultSourceNamespace;
  }
  const ModelIdentity desired{hasSource ? model : nullptr, hasSource ? model->metadataRevision() : 0, sourceNamespace};
  const bool nativeMatches = native && native->sourceNamespace == sourceNamespace;
  if (ready(state.identityJob)) {
    auto building = std::exchange(state.building, {});
    try {
      auto labels = state.identityJob.get();
      if (building == desired) state.labels = std::make_shared<const BimSensorLabelMap>(std::move(labels));
    } catch (const std::exception& error) {
      if (building == desired) state.identityStatus = error.what();
    }
    if (building == desired) state.checked = std::move(building);
  }
  if (state.checked != desired) state.labels.reset();
  if (state.checked != desired && !state.identityJob.valid()) {
    state.identityStatus.clear();
    if (hasSource && !nativeMatches) {
      const auto layers = model->modelSourceFingerprints();
      state.building = desired;
      state.identityJob = std::async(std::launch::async,
          [path = model->modelPath(), scale = activeAuxiliaryImportScale_, ns = sourceNamespace,
           fingerprints = std::vector(layers.begin(), layers.end())] {
            return BimManager::prepareEquipmentIdentity(path, scale, ns, fingerprints);
          });
    } else state.checked = desired;
  }
  const auto* labels = nativeMatches ? native : state.labels.get();
  if (state.catalogLabels != labels || state.catalogIdentity != desired) {
    state.catalogLabels = labels;
    state.catalogIdentity = desired;
    state.catalog.reset();
    if (labels) state.catalog.emplace(assetCatalog(*labels));
    state.rows.reset();
  }
  if (state.pendingRecording && !state.identityJob.valid()) {
    auto pending = std::move(*std::exchange(state.pendingRecording, std::nullopt));
    try {
      if (pending.modelAtOpen != modelAtOpen)
        throw std::invalid_argument("The BIM model changed while opening the recording. Open it again with the matching model.");
      mountBimTwinReplay(std::move(pending.replay), pending.path, pending.follow ? pending.path : fs::path{}, {},
                         pending.history ? &*pending.history : nullptr);
      state.recordingStatus.clear();
    } catch (const std::exception& error) { state.recordingStatus = error.what(); }
  }
  if (bimTwin_) refreshBimTwinBinding();

  auto [asset, label] = selectedAsset(model, labels, selectedBimObjectIndex_);
  for (const auto& request : requests) {
    try {
      if (request.command == Command::Upsert || request.command == Command::Remove) state.edit(request, asset, sourceNamespace);
      else if (request.command == Command::OpenRecording && !hasSource)
        throw std::invalid_argument("Load the recording's BIM model first.");
      else state.requestFile(request, modelAtOpen);
    } catch (const std::exception& error) {
      if (request.command == Command::OpenRecording) state.recordingStatus = error.what();
      else state.status = error.what();
    }
  }
  if (!gui.bimEquipmentVisible()) return;
  if (!state.rows) {
    auto rows = std::make_shared<std::vector<ui::BimEquipmentBindingRow>>();
    rows->reserve(state.document.bindings.size());
    for (const auto& binding : state.document.bindings) {
      const auto resolution = state.catalog && state.document.sourceNamespace == sourceNamespace ? state.catalog->resolve(binding) :
          TwinEquipmentResolution{.diagnostic = "No verified BIM occurrence catalog for this mapping"};
      rows->push_back({binding, resolution});
    }
    state.rows = std::move(rows);
  }

  auto readings = std::make_shared<std::vector<ui::BimEquipmentReadingRow>>();
  std::optional<uint64_t> sampleTime;
  std::string clockId;
  std::string recordingStatus = state.recordingStatus;
  if (bimTwin_) {
    clockId = bimTwin_->replay->recording().clockId;
    sampleTime = bimTwin_->sample.timestampNanoseconds;
    if (recordingStatus.empty()) recordingStatus = !bimTwin_->sourceError.empty() ? bimTwin_->sourceError : bimTwin_->followError;
  }
  if (asset) {
    using Key = std::pair<std::string_view, std::string_view>;
    std::map<Key, ui::BimEquipmentReadingRow> rows;
    for (const auto& entry : *state.rows) {
      if (entry.resolution.status != TwinEquipmentResolution::Status::Resolved || entry.resolution.entityId != asset->entityId) continue;
      const auto& binding = entry.binding;
      rows.try_emplace(Key{binding.source, binding.channel}, ui::BimEquipmentReadingRow{
          binding.source, binding.channel, binding.name, binding.unit, binding.type});
    }
    if (bimTwin_ && bimTwin_->sourceError.empty() && sourceNamespace == bimTwin_->replay->recording().sourceNamespace) {
      const auto replayTime = bimTwinEquipmentTime();
      const auto staleAfter = bimTwin_->replay->recording().staleAfterNanoseconds;
      for (const auto& track : bimTwin_->sample.tracks) {
        const auto* measurement = std::get_if<robotics::TwinEquipmentMeasurement>(&track.event.payload);
        if (!measurement || track.event.entityId != asset->entityId) continue;
        const auto time = track.event.timestampNanoseconds;
        rows.insert_or_assign(Key{track.event.source, measurement->channel}, ui::BimEquipmentReadingRow{
            track.event.source, measurement->channel, measurement->name, measurement->unit, measurement->type, track.event,
            replayTime >= time && replayTime - time > staleAfter});
      }
    }
    readings->reserve(rows.size());
    for (auto& [key, row] : rows) readings->push_back(std::move(row));
  }
  const bool busy = state.fileJob.valid() || state.pendingRecording.has_value() || state.identityJob.valid();
  std::string status = state.status;
  if (status.empty() && !state.identityStatus.empty()) status = state.identityStatus;
  if (status.empty() && state.identityJob.valid()) status = "Resolving the loaded BIM occurrence identities…";
  gui.setBimEquipmentState({.bindingsPath = state.bindingsPath, .recordingPath = bimTwin_ ? bimTwin_->recordingPath : fs::path{},
      .status = std::move(status), .recordingStatus = std::move(recordingStatus), .sourceNamespace = hasSource ? sourceNamespace : std::string{},
      .clockId = std::move(clockId), .selectedLabel = std::move(label), .selectedAsset = std::move(asset),
      .bindings = state.rows, .readings = std::move(readings), .sampleTimestampNanoseconds = sampleTime,
      .busy = busy, .dirty = state.dirty, .following = bimTwin_ && bimTwin_->followLatest});
}

} // namespace container::renderer
