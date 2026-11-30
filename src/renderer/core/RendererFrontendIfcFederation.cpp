#include "Container/renderer/core/RendererFrontend.h"

#include "Container/app/AppConfig.h"
#include "Container/geometry/IfcFederation.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/lighting/DdgiManager.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/IfcFederationWorkspace.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewProjectRecovery.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/SwapChainManager.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <future>
#include <random>
#include <stdexcept>
#include <utility>

#include <glm/gtc/type_ptr.hpp>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
namespace ifc = geometry::ifc;
using Command = ui::IfcSourcesCommand;
using Coordinates = util::IfcFederationCoordinateEvidence;
using Units = util::IfcFederationUnitEvidence;

struct FederationDocument {
  util::IfcFederationWorkspace workspace;
  fs::path path;
  // Same ordering as the workspace. A failed open keeps its reference and a
  // diagnostic, while a failed reload keeps the previously imported payload.
  struct SourceState {
    std::shared_ptr<const ifc::IfcFederationSource> retained;
    bool placed{};
    std::string diagnostic;
  };
  std::vector<SourceState> states;
};

struct PreparedFederation {
  FederationDocument document;
  std::optional<BimManager::PreparedScene> scene;
};

fs::path AbsoluteIfcPath(std::string_view text) {
  const auto path = fs::absolute(util::pathFromUtf8(text)).lexically_normal();
  auto extension = path.extension().string();
  std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return std::tolower(c); });
  if (extension != ".ifc") throw std::runtime_error("Choose a native .ifc source file.");
  return path;
}

std::string NewWorkspaceKey() {
  std::random_device random;
  return std::format("ifc-{:08x}{:08x}{:08x}{:08x}", random(), random(), random(), random());
}

util::IfcFederationMatrix SaveMatrix(const glm::dmat4& matrix) {
  util::IfcFederationMatrix saved{};
  std::copy_n(glm::value_ptr(matrix), saved.size(), saved.begin());
  return saved;
}

std::optional<glm::dmat4> ReadMatrix(const util::IfcFederationSource& source) {
  if (!source.projectFromSourceMeters) return std::nullopt;
  return glm::make_mat4(source.projectFromSourceMeters->data());
}

size_t SourcePosition(const FederationDocument& document, std::string_view key) {
  const auto& sources = document.workspace.sources;
  const auto found = std::ranges::find(sources, key, &util::IfcFederationSource::key);
  if (found == sources.end()) throw std::runtime_error("The IFC source is no longer in this workspace.");
  return static_cast<size_t>(found - sources.begin());
}

std::string_view CoordinateLabel(Coordinates evidence) {
  switch (evidence) {
  case Coordinates::SharedEngineering: return "Workspace origin";
  case Coordinates::IfcMapConversion: return "IFC map conversion";
  case Coordinates::Manual: return "Explicit placement";
  default: return "Unestablished";
  }
}

void LoadSource(FederationDocument& document, size_t index, bool verify, std::stop_token stop) {
  auto& source = document.workspace.sources[index];
  auto& state = document.states[index];
  state.retained = std::make_shared<ifc::IfcFederationSource>(ifc::LoadIfcFederationSource(
      source.path, verify ? std::optional{source.fingerprint} : std::nullopt, stop));
  source.fingerprint = state.retained->fingerprint;
  state.diagnostic.clear();
}

PreparedFederation PrepareFederation(FederationDocument document, const ui::IfcSourcesRequest& request,
                                     bool generateLods, std::stop_token stop) {
  auto& sources = document.workspace.sources;
  std::optional<size_t> reload;
  bool requirePlacedOnReload = false;
  switch (request.command) {
  case Command::Open:
    document.path = fs::absolute(util::pathFromUtf8(request.path)).lexically_normal();
    document.workspace = util::LoadIfcFederationWorkspace(document.path);
    document.states.assign(sources.size(), {});
    for (size_t index = 0; index < sources.size(); ++index) {
      try {
        LoadSource(document, index, true, stop);
      } catch (const std::exception& error) {
        if (stop.stop_requested()) throw;
        document.states[index].diagnostic = error.what();
      }
    }
    break;
  case Command::Add: {
    if (sources.size() >= util::kMaxIfcFederationSources)
      throw std::runtime_error("The IFC workspace has reached its source limit.");
    if (document.workspace.key.empty()) document.workspace.key = NewWorkspaceKey();
    const auto path = AbsoluteIfcPath(request.path);
    std::string key;
    do { key = NewWorkspaceKey(); }
    while (std::ranges::find(sources, key, &util::IfcFederationSource::key) != sources.end());
    sources.push_back({.key = std::move(key),
                       .name = request.name.empty() ? util::pathToUtf8(path.stem()) : request.name,
                       .path = path});
    document.states.emplace_back();
    LoadSource(document, sources.size() - 1, false, stop);
    break;
  }
  case Command::Reload: {
    reload = SourcePosition(document, request.sourceKey);
    auto& source = sources[*reload];
    requirePlacedOnReload = document.states[*reload].placed;
    if (!request.path.empty()) source.path = AbsoluteIfcPath(request.path);
    LoadSource(document, *reload, false, stop);
    break;
  }
  case Command::SetVisibility:
    sources[SourcePosition(document, request.sourceKey)].visible = request.visible;
    break;
  case Command::ApplyPlacement: {
    const auto index = SourcePosition(document, request.sourceKey);
    if (!document.states[index].retained)
      throw std::runtime_error("Reload this IFC file before changing its placement.");
    if (!request.projectFromSourceMetres)
      throw std::runtime_error("Enter a rigid IFC placement.");
    auto& source = sources[index];
    source.projectFromSourceMeters = SaveMatrix(*request.projectFromSourceMetres);
    source.coordinateEvidence = Coordinates::Manual;
    source.coordinateReference.clear();
    source.metresPerSourceUnit = request.declaredMetresPerSourceUnit;
    source.unitEvidence = source.metresPerSourceUnit ? Units::Manual : Units::Unknown;
    util::ValidateIfcFederationWorkspace(document.workspace);
    break;
  }
  default:
    throw std::logic_error("Unexpected IFC source preparation command.");
  }

  std::vector<ifc::IfcFederationInput> inputs;
  inputs.reserve(sources.size());
  for (size_t index = 0; index < sources.size(); ++index) {
    const auto& source = sources[index];
    inputs.push_back({source.key, document.states[index].retained.get(), source.visible,
        ReadMatrix(source), source.unitEvidence == Units::Manual ? source.metresPerSourceUnit : std::nullopt});
  }
  auto composition = ifc::ComposeIfcFederation(inputs, stop);
  std::vector<util::ContentFingerprint> fingerprints;
  for (size_t index = 0; index < sources.size(); ++index) {
    auto& state = document.states[index];
    if (!state.retained) continue;
    auto& source = sources[index];
    const auto& receipt = composition.sources[index];
    state.placed = receipt.federationFromProjectMetres.has_value() && receipt.metresPerSourceUnit.has_value();
    state.diagnostic = receipt.diagnostic;
    if (reload == index && requirePlacedOnReload && !state.placed)
      throw std::runtime_error("The reloaded source could not be placed. " + state.diagnostic);
    if (source.unitEvidence != Units::Manual) {
      source.metresPerSourceUnit = receipt.metresPerSourceUnit;
      source.unitEvidence = source.metresPerSourceUnit ? Units::Ifc : Units::Unknown;
    }
    if (state.placed && !source.projectFromSourceMeters) {
      source.projectFromSourceMeters = SaveMatrix(*receipt.federationFromProjectMetres);
      source.coordinateEvidence = receipt.coordinateReference.empty()
          ? Coordinates::SharedEngineering : Coordinates::IfcMapConversion;
      source.coordinateReference = receipt.coordinateReference;
    }
    source.evidenceNote = state.diagnostic;
    if (state.placed && source.visible) fingerprints.push_back(source.fingerprint);
  }
  util::ValidateIfcFederationWorkspace(document.workspace);
  PreparedFederation prepared{std::move(document)};
  if (!composition.model.elements.empty()) {
    const auto& key = prepared.document.workspace.key;
    const auto digest = util::FingerprintContent(std::span(
        reinterpret_cast<const unsigned char*>(key.data()), key.size()), stop).digest;
    prepared.scene = BimManager::prepareIfcFederation(std::move(composition.model),
        fs::path("ifc-federation-" + digest + ".vsrfederation"), std::move(fingerprints), generateLods, stop);
  }
  return prepared;
}

std::optional<util::IfcFederationSelection> CaptureSelection(
    const FederationDocument& document, const BimManager* manager, uint32_t objectIndex) {
  const auto metadata = manager ? manager->metadataForObject(objectIndex) : std::nullopt;
  if (metadata) {
    const auto id = ifc::SplitIfcFederationSourceId(metadata->sourceId);
    if (!id) return std::nullopt;
    const auto& source = document.workspace.sources[SourcePosition(document, id->sourceKey)];
    return util::IfcFederationSelection{source.key, source.fingerprint, std::string(metadata->guid),
                                        std::string(id->rawSourceId)};
  }
  if (const auto& saved = document.workspace.selection) {
    const auto index = SourcePosition(document, saved->sourceKey);
    const auto& source = document.workspace.sources[index];
    if (!source.visible || !document.states[index].placed || saved->fingerprint != source.fingerprint)
      return saved;
  }
  return std::nullopt;
}

std::optional<uint32_t> ResolveSelection(const FederationDocument& document, const BimManager& manager) {
  const auto& selection = document.workspace.selection;
  if (!selection) return std::nullopt;
  const auto index = SourcePosition(document, selection->sourceKey);
  if (!document.workspace.sources[index].visible ||
      document.workspace.sources[index].fingerprint != selection->fingerprint) return std::nullopt;
  const bool hasSourceId = !selection->ifcSourceId.empty();
  const auto matches = hasSourceId ? manager.objectIndicesForSourceId(
      ifc::QualifyIfcFederationSourceId(selection->sourceKey, selection->ifcSourceId))
      : manager.objectIndicesForGuid(selection->ifcGuid);
  std::optional<uint32_t> resolved;
  std::string_view resolvedId;
  for (const uint32_t object : matches) {
    const auto row = manager.metadataForObject(object);
    if (!row || (!selection->ifcGuid.empty() && row->guid != selection->ifcGuid)) continue;
    const auto identity = ifc::SplitIfcFederationSourceId(row->sourceId);
    if (!identity || identity->sourceKey != selection->sourceKey) continue;
    if (resolved && resolvedId != row->sourceId) return std::nullopt;
    resolved = object;
    resolvedId = row->sourceId;
  }
  return resolved;
}

} // namespace

struct RendererFrontend::IfcFederationSession {
  FederationDocument active;
  std::future<PreparedFederation> pending;
  std::stop_source stop;
  uint64_t generation{};
  Command preparing{};
  std::string affectedSource;
  std::string diagnostic;
  bool error{};
};

std::string_view RendererFrontend::ifcFederationWorkspaceKey() const noexcept {
  return ifcFederation_ ? std::string_view(ifcFederation_->active.workspace.key) : std::string_view{};
}

bool RendererFrontend::ifcFederationOwnsBimSlot() const noexcept {
  return ifcFederation_ && (!ifcFederationWorkspaceKey().empty() || ifcFederation_->pending.valid());
}

void RendererFrontend::stopIfcFederation() {
  if (!ifcFederation_) return;
  ifcFederation_->stop.request_stop();
  if (ifcFederation_->pending.valid()) ifcFederation_->pending.wait();
  ifcFederation_.reset();
}

void RendererFrontend::processIfcFederationUi() {
  if (!subs_.guiManager) return;
  auto& gui = *subs_.guiManager;
  const auto request = gui.consumeIfcSourcesRequest();
  if (!request && !ifcFederation_) return;
  if (!ifcFederation_) ifcFederation_ = std::make_shared<IfcFederationSession>();
  auto& session = *ifcFederation_;

  const auto install = [&](std::optional<BimManager::PreparedScene>& scene, bool keepView) {
    finishEditGestures();
    if (subs_.ddgiManager) subs_.ddgiManager->synchronizeAsync();
    if (vkDeviceWaitIdle(svc_.ctx.deviceWrapper->device()) != VK_SUCCESS)
      throw std::runtime_error("Could not retire the previous IFC scene's GPU work.");
    std::unique_ptr<BimManager> candidate;
    const auto publishDescriptors = [&](const BimManager* manager) {
      publishSceneObjectDescriptors();
      if (manager && manager->hasScene())
        subs_.sceneManager->updateAuxiliaryDescriptorSets(buffers_.cameras, manager->objectBuffers());
    };
    try {
      if (scene) {
        candidate = std::make_unique<BimManager>(svc_.ctx.deviceWrapper, svc_.allocationManager, svc_.pipelineManager);
        candidate->resizeObjectFrames(static_cast<uint32_t>(svc_.swapChainManager.imageCount()));
        candidate->createMeshletResidencyResources(util::executableDirectory());
        candidate->loadPreparedScene(std::move(*scene), *subs_.sceneManager);
        if (!candidate->hasScene()) throw std::runtime_error("The visible IFC sources have no drawable scene.");
      }
      publishDescriptors(candidate.get());
    } catch (...) {
      publishDescriptors(subs_.bimManager.get());
      throw;
    }
    subs_.bimManager.swap(candidate);
    try {
      syncSceneProviders();
    } catch (...) {
      subs_.bimManager.swap(candidate);
      publishDescriptors(subs_.bimManager.get());
      syncSceneProviders();
      throw;
    }
    const auto previousVisibility = bimViewpointVisibility_;
    setBimViewpointVisibility(keepView ? previousVisibility.get() : nullptr);
    activeAuxiliaryModelPath_.clear();
    activeAuxiliaryImportScale_ = 1.0f;
    selectedBimObjectIndex_ = UINT32_MAX;
    selectedBimDrawCommands_.clear();
    selectedBimNativePointDrawCommands_.clear();
    selectedBimNativeCurveDrawCommands_.clear();
    selectionNavigationAnchor_ = {};
    clearHoveredMeshNode();
    clearMeasurementCandidate();
    synchronizeSurfaceSelection();
    pollBimClash();
    pollBimSunHours();
    bimInspectionCache_.clear();
    invalidateDepthVisibilityFrames();
    if (subs_.ddgiManager) subs_.ddgiManager->resetSceneHistory();
    if (!keepView && subs_.bimManager) resetCameraForActiveScene();
  };

  try {
    if (request && request->documentGeneration == session.generation && request->command == Command::Cancel) {
      if (session.pending.valid()) session.stop.request_stop();
    }
    if (session.pending.valid() && session.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
      if (session.stop.stop_requested()) {
        session.pending = {};
        session.diagnostic = "IFC source operation cancelled.";
      } else {
        auto candidate = session.pending.get();
        const bool opening = session.preparing == Command::Open || ifcFederationWorkspaceKey().empty();
        if (!opening)
          candidate.document.workspace.selection = CaptureSelection(session.active, subs_.bimManager.get(), selectedBimObjectIndex_);
        const bool entering = ifcFederationWorkspaceKey().empty();
        if (entering) updateReviewRecovery(true);
        install(candidate.scene, !opening);
        session.active = std::move(candidate.document);
        if (entering) {
          reviewProject_.reset();
          reviewInspection_.reset();
          restoreConstructionSchedule(std::nullopt);
        }
        ++session.generation;
        if (subs_.bimManager) {
          if (const auto object = ResolveSelection(session.active, *subs_.bimManager)) selectBimObject(*object);
        }
        session.diagnostic = session.preparing == Command::Reload ? "Reloaded IFC source." : "Updated IFC workspace.";
      }
    }

    if (request && request->documentGeneration == session.generation && request->command != Command::Cancel) {
      if (session.pending.valid() || modelLoadPending())
        throw std::runtime_error("Finish the current model operation first.");
      session.error = false;
      session.diagnostic.clear();
      switch (request->command) {
      case Command::Close: {
        if (!ifcFederationWorkspaceKey().empty()) {
          std::optional<BimManager::PreparedScene> empty;
          install(empty, false);
          session.active = {};
          beginReviewRecoveryContext({});
          ++session.generation;
        }
        session.diagnostic = "Closed IFC workspace.";
        break;
      }
      case Command::Rename: {
        auto proposed = session.active.workspace;
        proposed.sources[SourcePosition(session.active, request->sourceKey)].name = request->name;
        util::ValidateIfcFederationWorkspace(proposed);
        session.active.workspace = std::move(proposed);
        ++session.generation;
        break;
      }
      case Command::Save: {
        auto proposed = session.active.workspace;
        proposed.selection = CaptureSelection(session.active, subs_.bimManager.get(), selectedBimObjectIndex_);
        auto path = request->path.empty() ? session.active.path :
            fs::absolute(util::pathFromUtf8(request->path)).lexically_normal();
        util::SaveIfcFederationWorkspace(path, proposed);
        session.active.workspace = std::move(proposed);
        session.active.path = std::move(path);
        ++session.generation;
        session.diagnostic = "Saved IFC workspace.";
        break;
      }
      default: {
        session.stop = std::stop_source{};
        session.preparing = request->command;
        session.affectedSource = request->sourceKey;
        session.pending = std::async(std::launch::async,
            [document = session.active, input = *request,
             lods = svc_.config.geometryLodErrorPixels > 0.0f, stop = session.stop.get_token()]() mutable {
              return PrepareFederation(std::move(document), input, lods, stop);
            });
        break;
      }
      }
    }
  } catch (const std::exception& error) {
    session.error = true;
    session.diagnostic = error.what();
    gui.setStatusMessage("IFC Sources: " + session.diagnostic);
  }

  ui::IfcSourcesUiState state{.documentGeneration = session.generation,
      .workspacePath = util::pathToUtf8(session.active.path), .busy = session.pending.valid(),
      .diagnostic = session.diagnostic, .diagnosticIsError = session.error};
  for (size_t index = 0; index < session.active.workspace.sources.size(); ++index) {
    const auto& source = session.active.workspace.sources[index];
    const auto& imported = session.active.states[index];
    state.rows.push_back({.key = source.key, .name = source.name, .path = util::pathToUtf8(source.path),
        .visible = source.visible, .busy = state.busy && session.affectedSource == source.key,
        .placed = imported.placed,
        .status = !imported.retained ? "Unavailable" : !imported.placed ? "Placement required" :
            !source.visible ? "Hidden" : "Ready",
        .diagnostic = imported.diagnostic, .metresPerSourceUnit = source.metresPerSourceUnit,
        .unitManual = source.unitEvidence == Units::Manual,
        .coordinateEvidence = std::string(CoordinateLabel(source.coordinateEvidence)),
        .projectFromSourceMetres = ReadMatrix(source)});
  }
  gui.setIfcSourcesUiState(std::move(state));
}

} // namespace container::renderer
