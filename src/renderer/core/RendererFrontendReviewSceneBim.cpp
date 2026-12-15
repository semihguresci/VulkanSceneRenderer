#include "Container/renderer/core/RendererFrontend.h"

#include "Container/geometry/IfcFederation.h"
#include "Container/geometry/IfcTessellatedLoader.h"
#include "Container/geometry/IfcxLoader.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/lighting/DdgiManager.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewProject.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/SwapChainManager.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
namespace ifc = geometry::ifc;
namespace ifcx = geometry::ifcx;
using Asset = util::ReviewSceneAsset;
using Model = geometry::dotbim::Model;

struct CachedBimAsset {
  Asset source;
  std::shared_ptr<const Model> model;
  std::string error;
};

struct VisibleBimInstance {
  uint64_t id;
  std::shared_ptr<const Model> asset;
  glm::dmat4 rendererFromImported;

  bool operator==(const VisibleBimInstance&) const = default;
};

std::string lowerExtension(const fs::path& path) {
  auto extension = util::pathToUtf8(path.extension());
  for (auto& ch : extension) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return extension;
}

void verifyIfcxLayers(const ifcx::SourceSnapshot& source, const Asset& expected) {
  std::map<fs::path, util::ContentFingerprint> recorded;
  recorded.emplace(fs::weakly_canonical(expected.path), expected.fingerprint);
  for (const auto& dependency : expected.dependencies) {
    const auto path = fs::weakly_canonical(expected.path.parent_path() / dependency.path);
    if (!recorded.emplace(path, dependency.fingerprint).second)
      throw std::runtime_error("The authored IFCX asset repeats a recorded layer.");
  }
  if (source.layers.size() != recorded.size())
    throw std::runtime_error("The authored IFCX asset layer inventory changed.");
  for (const auto& layer : source.layers) {
    const auto match = recorded.find(fs::weakly_canonical(layer.path));
    if (match == recorded.end() || match->second != layer.fingerprint)
      throw std::runtime_error("An authored IFCX asset layer changed since it was recorded.");
    recorded.erase(match);
  }
}

Model loadAsset(const Asset& asset) {
  const auto extension = lowerExtension(asset.path);
  Model model;
  if (extension == ".ifcx") {
    const auto snapshot = ifcx::PrepareSource(asset.path);
    verifyIfcxLayers(snapshot, asset);
    model = ifcx::LoadFromSnapshot(snapshot);
  } else {
    if (!asset.dependencies.empty())
      throw std::runtime_error("The authored BIM asset has unexpected external layers.");
    util::ContentFingerprint fingerprint;
    if (extension == ".ifc")
      model = ifc::LoadFromFile(asset.path, 1.0f, {}, &fingerprint, ifc::SurfaceRecovery::Display);
    else if (extension == ".bim")
      model = geometry::dotbim::LoadFromFile(asset.path, 1.0f, {}, &fingerprint);
    else
      throw std::invalid_argument("Authored BIM assets must use IFC, IFCX or dotBIM.");
    if (fingerprint != asset.fingerprint)
      throw std::runtime_error("This BIM asset differs from the recorded revision.");
  }
  if (model.elements.empty() || model.vertices.empty() || model.indices.empty())
    throw std::runtime_error("This BIM asset contains no drawable geometry.");
  return model;
}

double authoredUnitScale(const Asset& asset, const Model& model, double projectMetresPerUnit) {
  std::optional<double> metresPerImportedUnit;
  const auto& units = model.unitMetadata;
  if (asset.metresPerSourceUnit && units.hasEffectiveImportScale && units.effectiveImportScale > 0.0f)
    metresPerImportedUnit = *asset.metresPerSourceUnit / units.effectiveImportScale;
  else if (model.semanticUnitContext)
    metresPerImportedUnit = model.semanticUnitContext->metersPerImportedUnit;
  else if (units.hasMetersPerUnit && units.hasEffectiveImportScale && units.effectiveImportScale > 0.0f)
    metresPerImportedUnit = double(units.metersPerUnit) / units.effectiveImportScale;

  if (!metresPerImportedUnit) return 1.0;
  const double scale = *metresPerImportedUnit / projectMetresPerUnit;
  if (!std::isfinite(scale) || scale <= 0.0) throw std::runtime_error("Invalid authored BIM asset unit scale.");
  return scale;
}

} // namespace

struct RendererFrontend::AuthoredBim {
  const BimManager* published{};
  fs::path publishedPath;
  std::unique_ptr<BimManager> baseManager;
  std::optional<util::ReviewProjectSource> baseSource;
  std::shared_ptr<const Model> baseModel;
  std::shared_ptr<const ui::ViewpointComponentVisibility> baseVisibility;
  std::map<std::string, CachedBimAsset, std::less<>> assets;
  std::vector<VisibleBimInstance> displayed;

  bool owns(const BimManager* current) const {
    return current && published == current && publishedPath == current->loadedSourcePath();
  }
};

std::optional<util::ReviewProjectSource> RendererFrontend::authoredSceneBaseBim() const {
  return authoredBim_ && authoredBim_->owns(subs_.bimManager.get()) ? authoredBim_->baseSource : std::nullopt;
}

std::map<uint64_t, std::string> RendererFrontend::publishReviewSceneBim(std::span<const AuthoredBimInstance> instances) {
  if (authoredBim_ && !authoredBim_->owns(subs_.bimManager.get())) retireReviewSceneBim();
  if (instances.empty()) {
    retireReviewSceneBim();
    return {};
  }
  std::map<uint64_t, std::string> unavailable;
  if (ifcFederationOwnsBimSlot()) {
    for (const auto& instance : instances)
      unavailable.emplace(instance.id, "Authored BIM geometry cannot share the active IFC federation slot.");
    return unavailable;
  }

  const auto* base = authoredBim_ ? authoredBim_->baseManager.get() : subs_.bimManager.get();
  const auto baseMetresPerUnit = base ? base->modelMetersPerRendererUnit() : std::nullopt;
  const auto projectMetresPerUnit = baseMetresPerUnit ? baseMetresPerUnit : gltfMeasurementScale();
  const auto baseTranslation = base && base->hasScene() ? base->rootTranslation() : glm::vec3(0.0f);
  const auto fromProject = glm::translate(glm::dmat4(1.0), -glm::dvec3(baseTranslation));
  auto next = std::make_shared<AuthoredBim>();
  for (const auto& instance : instances) {
    if (!instance.asset || instance.asset->kind != util::ReviewSceneAssetKind::Bim) {
      unavailable.emplace(instance.id, "The authored BIM asset is unavailable.");
      continue;
    }
    const auto& asset = *instance.asset;
    auto [slot, inserted] = next->assets.try_emplace(asset.id);
    auto& cached = slot->second;
    if (inserted) {
      if (authoredBim_) {
        const auto previous = authoredBim_->assets.find(asset.id);
        if (previous != authoredBim_->assets.end() && previous->second.model && previous->second.source == asset)
          cached = previous->second;
      }
      if (!cached.model) {
        cached.source = asset;
        try {
          cached.model = std::make_shared<Model>(loadAsset(asset));
        } catch (const std::runtime_error& error) {
          cached.error = error.what();
        } catch (const std::invalid_argument& error) {
          cached.error = error.what();
        }
      }
    }
    if (!cached.model) {
      unavailable.emplace(instance.id, cached.error);
      continue;
    }
    if (instance.visible) {
      const auto scale = authoredUnitScale(asset, *cached.model, projectMetresPerUnit.value_or(1.0));
      const auto transform = glm::scale(fromProject * instance.world, glm::dvec3(scale));
      next->displayed.push_back({instance.id, cached.model, transform});
    }
  }
  if (next->displayed.empty()) {
    retireReviewSceneBim();
    return unavailable;
  }
  if (authoredBim_ && authoredBim_->displayed == next->displayed) {
    authoredBim_->assets.swap(next->assets);
    return unavailable;
  }

  if (authoredBim_) {
    next->baseSource = authoredBim_->baseSource;
    next->baseModel = authoredBim_->baseModel;
    next->baseVisibility = authoredBim_->baseVisibility;
  } else if (base && base->hasScene()) {
    next->baseSource = captureReviewProjectSource(true);
    auto prepared = BimManager::prepareScene(util::pathToUtf8(next->baseSource->path), activeAuxiliaryImportScale_);
    if (!std::ranges::equal(prepared.sourceLayerFingerprints, base->modelSourceFingerprints()))
      throw std::runtime_error("The existing BIM source changed. Restore it before adding authored BIM geometry.");
    next->baseModel = std::make_shared<Model>(std::move(prepared.model));
    next->baseVisibility = bimViewpointVisibility_;
  }

  std::vector<ifc::AuthoredBimInput> sources;
  sources.reserve(next->displayed.size());
  std::unordered_set<const Model*> visibleAssets;
  for (const auto& instance : next->displayed) {
    sources.push_back({"review-" + std::to_string(instance.id), instance.asset.get(), instance.rendererFromImported});
    visibleAssets.insert(instance.asset.get());
  }
  std::vector<util::ContentFingerprint> fingerprints;
  if (base) fingerprints.assign(base->modelSourceFingerprints().begin(), base->modelSourceFingerprints().end());
  for (const auto& entry : next->assets) {
    const auto& cached = entry.second;
    if (!visibleAssets.contains(cached.model.get())) continue;
    fingerprints.push_back(cached.source.fingerprint);
    for (const auto& dependency : cached.source.dependencies) fingerprints.push_back(dependency.fingerprint);
  }
  auto model = ifc::ComposeAuthoredBim(next->baseModel.get(), sources);
  if (!next->baseModel && projectMetresPerUnit) {
    model.semanticUnitContext = geometry::dotbim::SemanticUnitContext{
        .metersPerImportedUnit = projectMetresPerUnit, .provenance = "Review project renderer calibration"};
  }
  auto prepared = BimManager::prepareIfcFederation(std::move(model),
      fs::path("authored-review-bim.vsrfederation"), std::move(fingerprints), false);
  if (subs_.ddgiManager) subs_.ddgiManager->synchronizeAsync();
  if (vkDeviceWaitIdle(svc_.ctx.deviceWrapper->device()) != VK_SUCCESS)
    throw std::runtime_error("Could not retire the previous authored BIM GPU work.");

  auto candidate = std::make_unique<BimManager>(svc_.ctx.deviceWrapper, svc_.allocationManager, svc_.pipelineManager);
  candidate->resizeObjectFrames(static_cast<uint32_t>(svc_.swapChainManager.imageCount()));
  candidate->createMeshletResidencyResources(util::executableDirectory());
  const auto publishDescriptors = [&](const BimManager* manager) {
    publishSceneObjectDescriptors();
    if (manager && manager->hasScene())
      subs_.sceneManager->updateAuxiliaryDescriptorSets(buffers_.cameras, manager->objectBuffers());
  };
  try {
    candidate->loadPreparedScene(std::move(prepared), *subs_.sceneManager);
    if (!candidate->hasScene()) throw std::runtime_error("The authored BIM instances have no drawable scene.");
    next->publishedPath = candidate->loadedSourcePath();
    candidate->setRootTranslation(baseTranslation);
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
  next->published = subs_.bimManager.get();
  next->baseManager = authoredBim_ ? std::move(authoredBim_->baseManager) : std::move(candidate);
  authoredBim_ = std::move(next);

  setBimViewpointVisibility(nullptr);
  selectedBimObjectIndex_ = std::numeric_limits<uint32_t>::max();
  selectedBimDrawCommands_.clear();
  selectedBimNativePointDrawCommands_.clear();
  selectedBimNativeCurveDrawCommands_.clear();
  selectionNavigationAnchor_ = {};
  clearMeasurementCandidate();
  synchronizeSurfaceSelection();
  bimInspectionCache_.clear();
  invalidateDepthVisibilityFrames();
  if (subs_.ddgiManager) subs_.ddgiManager->resetSceneHistory();
  return unavailable;
}

void RendererFrontend::retireReviewSceneBim() {
  if (!authoredBim_) return;
  if (subs_.ddgiManager) subs_.ddgiManager->synchronizeAsync();
  if (vkDeviceWaitIdle(svc_.ctx.deviceWrapper->device()) != VK_SUCCESS)
    throw std::runtime_error("Could not retire the authored BIM GPU work.");
  if (!authoredBim_->owns(subs_.bimManager.get())) {
    authoredBim_.reset();
    return;
  }
  auto& previous = authoredBim_->baseManager;
  if (previous) previous->resizeObjectFrames(static_cast<uint32_t>(svc_.swapChainManager.imageCount()));
  const auto publishDescriptors = [&] {
    publishSceneObjectDescriptors();
    if (subs_.bimManager && subs_.bimManager->hasScene())
      subs_.sceneManager->updateAuxiliaryDescriptorSets(buffers_.cameras, subs_.bimManager->objectBuffers());
  };
  subs_.bimManager.swap(previous);
  try {
    publishDescriptors();
    syncSceneProviders();
  } catch (...) {
    subs_.bimManager.swap(previous);
    publishDescriptors();
    syncSceneProviders();
    throw;
  }
  const auto visibility = authoredBim_->baseVisibility;
  authoredBim_.reset();
  setBimViewpointVisibility(visibility.get());
  selectedBimObjectIndex_ = std::numeric_limits<uint32_t>::max();
  selectedBimDrawCommands_.clear();
  selectedBimNativePointDrawCommands_.clear();
  selectedBimNativeCurveDrawCommands_.clear();
  selectionNavigationAnchor_ = {};
  clearMeasurementCandidate();
  synchronizeSurfaceSelection();
  bimInspectionCache_.clear();
  invalidateDepthVisibilityFrames();
  if (subs_.ddgiManager) subs_.ddgiManager->resetSceneHistory();
}

} // namespace container::renderer
